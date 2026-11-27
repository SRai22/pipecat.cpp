#include "pipecat/services/llamacpp/llm.hpp"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "chat.h"
#include "common.h"
#include "llama.h"
#include "sampling.h"
#include "unicode.h"

#include "../ggml/log.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

struct LlamaCppModel::Impl {
  llama_model* model = nullptr;
  common_chat_templates_ptr templates;
  ~Impl() {
    templates.reset();
    if (model) llama_model_free(model);
  }
};

LlamaCppModel::LlamaCppModel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
LlamaCppModel::~LlamaCppModel() = default;

std::shared_ptr<LlamaCppModel> LlamaCppModel::load(const std::string& path, int gpu_layers) {
  static std::once_flag once;
  std::call_once(once, [] {
    llama_log_set(ggml_log_to_pipecat, nullptr);
    llama_backend_init();
  });
  auto impl = std::make_unique<Impl>();
  auto params = llama_model_default_params();
  params.n_gpu_layers = gpu_layers;
  impl->model = llama_model_load_from_file(path.c_str(), params);
  if (!impl->model) throw std::runtime_error("llama.cpp could not load the model " + path);
  impl->templates = common_chat_templates_init(impl->model, "");
  return std::shared_ptr<LlamaCppModel>(new LlamaCppModel(std::move(impl)));
}

namespace {

constexpr size_t PROMPT_CHUNK = 64;

double number_setting(const json::object& settings, std::string_view key, double fallback) {
  auto* v = settings.if_contains(key);
  return v && v->is_number() ? v->to_number<double>() : fallback;
}

std::string new_tool_call_id() {
  static uint64_t next = 0;  // Only touched on the event loop.
  return "call_llama_" + std::to_string(++next);
}

}  // namespace

/// A llama context and what its cache holds. Background steps keep it alive and take turns through the
/// mutex, so a cancelled request cannot leave a thread working on freed or half-updated state.
struct LlamaCppLLMService::Session {
  std::shared_ptr<LlamaCppModel> model;
  std::mutex mutex;
  llama_context* context = nullptr;
  llama_batch_ext* batch = nullptr;
  std::vector<llama_token> cached;

  ~Session() {
    if (batch) llama_batch_ext_free(batch);
    if (context) llama_free(context);
  }

  llama_memory_t memory() const { return llama_get_memory(context); }

  void forget() {
    llama_memory_clear(memory(), true);
    cached.clear();
  }

  /// Keeps the cached tokens `prompt` starts with and returns how many. At least the last prompt token
  /// is left to decode, to have its logits.
  size_t reuse(const std::vector<llama_token>& prompt) {
    size_t same = 0;
    while (same < cached.size() && same + 1 < prompt.size() && cached[same] == prompt[same]) ++same;
    // Some architectures cannot drop part of their memory.
    if (same == 0 || !llama_memory_seq_rm(memory(), 0, static_cast<llama_pos>(same), -1)) {
      forget();
      return 0;
    }
    cached.resize(same);
    return same;
  }

  /// Appends tokens to the cache; the logits of the last one are kept for sampling.
  void decode(const llama_token* tokens, size_t n) {
    llama_batch_ext_clear(batch);
    for (size_t i = 0; i < n; ++i) {
      auto index = llama_batch_ext_add_token(batch, 0, tokens[i]);
      auto position = static_cast<llama_pos>(cached.size() + i);
      llama_batch_ext_set_pos(batch, index, &position);
    }
    llama_batch_ext_set_output_logits(batch, static_cast<int32_t>(n) - 1, true);
    if (llama_process(context, LLAMA_PROCESS_TYPE_DECODE, batch) != 0) {
      forget();
      throw std::runtime_error("llama.cpp could not decode");
    }
    cached.insert(cached.end(), tokens, tokens + n);
  }
};

/// One reply in the making.
struct LlamaCppLLMService::Request {
  common_chat_session chat;
  std::vector<llama_token> prompt;
  common_sampler_ptr sampler;
  std::set<llama_token> preserved;
  int max_tokens = 0;

  size_t reused = 0;
  int generated = 0;

  /// One token's worth of output.
  struct Step {
    std::string piece;
    llama_token token = 0;
    bool end = false;
  };

  Step next(Session& s) {
    auto* vocab = llama_model_get_vocab(s.model->impl().model);
    Step step;
    step.token = common_sampler_sample(sampler.get(), s.context, -1);
    common_sampler_accept(sampler.get(), step.token, true);
    if (llama_vocab_is_eog(vocab, step.token)) {
      step.end = true;
      return step;
    }
    step.piece = common_token_to_piece(vocab, step.token, preserved.count(step.token) > 0);
    if (++generated >= max_tokens)
      step.end = true;
    else
      s.decode(&step.token, 1);
    return step;
  }
};

LlamaCppLLMService::LlamaCppLLMService(LlamaCppLLMOptions options)
    : LLMService(options.settings, options.llm, std::make_unique<OpenAILLMAdapter>(), "LlamaCppLLMService"),
      llama_(std::move(options)) {
  if (!llama_.model) throw std::invalid_argument("LlamaCppLLMService needs a model");
  session_ = new_session();
}

LlamaCppLLMService::~LlamaCppLLMService() = default;

std::shared_ptr<LlamaCppLLMService::Session> LlamaCppLLMService::new_session() const {
  auto session = std::make_shared<Session>();
  session->model = llama_.model;
  auto params = llama_context_default_params();
  params.n_ctx = static_cast<uint32_t>(llama_.context_size);
  params.n_threads = llama_.threads;
  params.n_threads_batch = llama_.threads;
  session->context = llama_init_from_model(llama_.model->impl().model, params);
  if (!session->context) throw std::runtime_error("llama.cpp could not create a context");
  session->batch = llama_batch_ext_init(session->context);
  return session;
}

std::shared_ptr<LlamaCppLLMService::Request> LlamaCppLLMService::make_request(const LLMContext& context,
                                                                              const InferenceOptions& overrides) {
  auto& model = llama_.model->impl();
  auto* vocab = llama_model_get_vocab(model.model);
  auto inv = invocation_params(context, overrides.system_instruction);

  common_chat_templates_inputs inputs;
  inputs.messages = common_chat_msgs_parse_oaicompat(common_json::parse(json::serialize(inv.messages)));
  if (!inv.tools.empty())
    inputs.tools = common_chat_tools_parse_oaicompat(common_json::parse(json::serialize(inv.tools)));
  if (inv.tool_choice == "none") inputs.tool_choice = COMMON_CHAT_TOOL_CHOICE_NONE;
  if (inv.tool_choice == "required") inputs.tool_choice = COMMON_CHAT_TOOL_CHOICE_REQUIRED;
  inputs.reasoning_format = COMMON_REASONING_FORMAT_DEEPSEEK;
  inputs.enable_thinking = false;

  auto request = std::make_shared<Request>();
  request->chat = common_chat_session(model.templates.get(), vocab, inputs);

  // Special tokens are only read as such from the template's own text: what a user typed stays text.
  for (auto& part : request->chat.prompt().parts) {
    auto tokens = common_tokenize(vocab, part.text, request->prompt.empty(), !part.is_input);
    request->prompt.insert(request->prompt.end(), tokens.begin(), tokens.end());
  }
  int room = llama_.context_size - static_cast<int>(request->prompt.size());
  if (request->prompt.empty() || room < 1)
    throw std::runtime_error("the prompt (" + std::to_string(request->prompt.size()) +
                             " tokens) does not fit the context size " + std::to_string(llama_.context_size));
  int wanted = overrides.max_tokens.value_or(static_cast<int>(number_setting(settings_, "max_tokens", room)));
  request->max_tokens = std::clamp(wanted, 1, room);

  common_params_sampling sampling;
  sampling.temp = static_cast<float>(number_setting(settings_, "temperature", sampling.temp));
  sampling.top_p = static_cast<float>(number_setting(settings_, "top_p", sampling.top_p));
  sampling.seed = static_cast<uint32_t>(number_setting(settings_, "seed", sampling.seed));
  request->chat.apply_sampling(sampling);
  request->preserved = sampling.preserved_tokens;
  request->sampler.reset(common_sampler_init(model.model, sampling));
  if (!request->sampler) throw std::runtime_error("llama.cpp could not create a sampler");
  return request;
}

namespace {

/// Runs the request, handing each new part of the answer text to `on_text` and returning the whole
/// parsed message. A template so it can use the service's private types.
template <typename Session, typename Request>
Awaitable<common_chat_msg> generate(std::shared_ptr<Session> session, std::shared_ptr<Request> request,
                                    std::function<Awaitable<void>(const std::string&)> on_text) {
  // The prompt, in chunks so a cancellation does not wait for all of it.
  auto prepare = [session, request] {
    std::lock_guard lock(session->mutex);
    request->reused = session->reuse(request->prompt);
  };
  co_await to_thread(prepare);
  for (size_t at = request->reused; at < request->prompt.size(); at += PROMPT_CHUNK) {
    auto decode = [session, request, at] {
      std::lock_guard lock(session->mutex);
      session->decode(request->prompt.data() + at, std::min(PROMPT_CHUNK, request->prompt.size() - at));
    };
    co_await to_thread(decode);
  }

  std::string text;  // Everything generated, to look for stop strings in.
  common_chat_input pending;
  size_t sent = 0;
  for (bool more = true; more;) {
    auto next = [session, request] {
      std::lock_guard lock(session->mutex);
      return request->next(*session);
    };
    auto step = co_await to_thread(next);
    more = !step.end;
    text += step.piece;
    // shortcut: a stop string spanning tokens may be spoken in part; hold text back if a model needs it.
    for (auto& stop : request->chat.additional_stops())
      if (!stop.empty() && text.find(stop) != std::string::npos) more = false;
    if (!step.piece.empty()) pending.append(step.piece, step.token);
    // A token can end inside a multi-byte character.
    if (pending.empty() || !common_utf8_is_complete(pending.text)) continue;
    auto& message = request->chat.feed(pending);
    pending = {};
    if (message.content.size() > sent) {
      auto added = message.content.substr(sent);
      sent = message.content.size();
      co_await on_text(added);
    }
  }
  // Output cut off inside a character is dropped.
  auto message = request->chat.finish();
  if (message.content.size() > sent) co_await on_text(message.content.substr(sent));
  co_return message;
}

}  // namespace

Awaitable<void> LlamaCppLLMService::process_context(LLMContextPtr context) {
  co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
  co_await start_processing_metrics();
  co_await start_ttfb_metrics();

  std::vector<FunctionCallFromLLM> calls;
  std::shared_ptr<Request> request;
  std::exception_ptr error;
  try {
    request = make_request(*context, {});
    std::function<Awaitable<void>(const std::string&)> on_text = [this](const std::string& added) -> Awaitable<void> {
      co_await stop_ttfb_metrics();
      co_await push_llm_text(added);
    };
    auto message = co_await generate(session_, request, on_text);
    for (auto& tc : message.tool_calls) {
      boost::system::error_code ec;
      auto args = json::parse(tc.arguments.empty() ? "{}" : tc.arguments, ec);
      if (ec || !args.is_object()) {
        logger::warning("{}: Failed to parse function call arguments: {}", name(), tc.arguments);
        continue;
      }
      calls.push_back({tc.name, tc.id.empty() ? new_tool_call_id() : tc.id, args.as_object(), context});
    }
  } catch (...) {
    error = std::current_exception();
  }
  if (error && is_cancellation(error)) std::rethrow_exception(error);

  if (request) {
    LLMTokenUsage usage;
    usage.prompt_tokens = static_cast<int64_t>(request->prompt.size());
    usage.completion_tokens = request->generated;
    usage.total_tokens = usage.prompt_tokens + usage.completion_tokens;
    usage.cache_read_input_tokens = static_cast<int64_t>(request->reused);
    co_await start_llm_usage_metrics(usage);
  }
  if (error) {
    co_await push_error("LLM completion error: " + exception_message(error), error);
  } else if (!calls.empty()) {
    // A turn that only calls tools produces no answer text, so the call ends TTFAT.
    if (reports_ttfat()) co_await stop_ttfat_metrics();
    co_await run_function_calls(std::move(calls));
  }

  co_await stop_processing_metrics();
  co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
}

Awaitable<std::optional<std::string>> LlamaCppLLMService::run_inference(const LLMContext& context,
                                                                        InferenceOptions options) {
  auto request = make_request(context, options);
  std::function<Awaitable<void>(const std::string&)> ignore = [](const std::string&) -> Awaitable<void> { co_return; };
  auto message = co_await generate(new_session(), request, ignore);
  if (message.content.empty()) co_return std::nullopt;
  co_return message.content;
}

}  // namespace pipecat
