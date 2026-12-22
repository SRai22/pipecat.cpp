#include "pipecat/services/openai/llm.hpp"

#include <stdexcept>

#include "pipecat/utils/network.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

json::object initial_settings(const OpenAILLMOptions& o) {
  json::object s = o.settings;
  s["model"] = o.model;
  return s;
}

std::optional<int64_t> int_at(const json::object& o, std::string_view key) {
  auto* v = o.if_contains(key);
  if (v && v->is_int64()) return v->as_int64();
  if (v && v->is_uint64()) return static_cast<int64_t>(v->as_uint64());
  return std::nullopt;
}

LLMTokenUsage token_usage(const json::object& usage) {
  LLMTokenUsage u;
  u.prompt_tokens = int_at(usage, "prompt_tokens").value_or(0);
  u.completion_tokens = int_at(usage, "completion_tokens").value_or(0);
  u.total_tokens = int_at(usage, "total_tokens").value_or(0);
  if (auto* d = usage.if_contains("prompt_tokens_details"); d && d->is_object())
    u.cache_read_input_tokens = int_at(d->as_object(), "cached_tokens");
  if (auto* d = usage.if_contains("completion_tokens_details"); d && d->is_object())
    u.reasoning_tokens = int_at(d->as_object(), "reasoning_tokens");
  return u;
}

}  // namespace

OpenAILLMService::OpenAILLMService(OpenAILLMOptions options, const char* type_name)
    : LLMService(initial_settings(options), options.llm, std::make_unique<OpenAILLMAdapter>(), type_name),
      openai_options_(std::move(options)) {}

std::vector<std::pair<std::string, std::string>> OpenAILLMService::request_headers() const {
  std::vector<std::pair<std::string, std::string>> h = openai_options_.headers;
  if (!openai_options_.api_key.empty()) h.emplace_back("Authorization", "Bearer " + openai_options_.api_key);
  h.emplace_back("Content-Type", "application/json");
  return h;
}

json::object OpenAILLMService::build_chat_completion_params(const LLMContext& context,
                                                            const InferenceOptions& overrides) {
  auto inv = invocation_params(context, overrides.system_instruction);
  json::object params;
  for (auto& [k, v] : settings_) params[k] = v;
  params["stream"] = true;
  params["stream_options"] = json::object{{"include_usage", true}};
  params["messages"] = std::move(inv.messages);
  if (!inv.tools.empty()) params["tools"] = std::move(inv.tools);
  if (!inv.tool_choice.is_null()) params["tool_choice"] = inv.tool_choice;
  if (overrides.max_tokens) params["max_tokens"] = *overrides.max_tokens;
  if (overrides.response_schema) {
    params["response_format"] = json::object{
        {"type", "json_schema"},
        {"json_schema", json::object{{"name", overrides.response_schema_name},
                                     {"strict", true},
                                     {"schema", *overrides.response_schema}}}};
  }
  return params;
}

Awaitable<void> OpenAILLMService::process_context(LLMContextPtr context) {
  co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
  co_await start_processing_metrics();
  co_await start_ttfb_metrics();

  struct ToolCall {
    std::string id, name, arguments;
  };
  std::vector<ToolCall> tool_calls;
  std::optional<LLMTokenUsage> usage;
  SSEParser sse;
  std::exception_ptr error;

  try {
    auto resolved = co_await resolve_files(*context);
    auto body = json::serialize(build_chat_completion_params(resolved));
    co_await HttpClient::stream(
        "POST", openai_options_.base_url + "/chat/completions", request_headers(), body,
        [&](std::string_view data) -> Awaitable<void> {
          for (auto& ev : sse.feed(data)) {
            if (ev.data == "[DONE]") continue;
            boost::system::error_code ec;
            auto chunk = json::parse(ev.data, ec);
            if (ec || !chunk.is_object()) continue;
            auto& c = chunk.as_object();
            if (auto* u = c.if_contains("usage"); u && u->is_object()) usage = token_usage(u->as_object());
            auto* choices = c.if_contains("choices");
            if (!choices || !choices->is_array() || choices->as_array().empty()) continue;
            co_await stop_ttfb_metrics();
            auto& choice = choices->as_array()[0].as_object();
            auto* delta = choice.if_contains("delta");
            if (!delta || !delta->is_object()) continue;
            auto& d = delta->as_object();
            if (auto* tcs = d.if_contains("tool_calls"); tcs && tcs->is_array() && !tcs->as_array().empty()) {
              // A turn that only calls tools produces no answer text, so the call ends TTFAT.
              if (reports_ttfat()) co_await stop_ttfat_metrics();
              for (auto& tcv : tcs->as_array()) {
                auto& tc = tcv.as_object();
                auto index = static_cast<size_t>(int_at(tc, "index").value_or(0));
                if (tool_calls.size() <= index) tool_calls.resize(index + 1);
                auto& call = tool_calls[index];
                if (auto* id = tc.if_contains("id"); id && id->is_string()) call.id = std::string(id->as_string());
                if (auto* fn = tc.if_contains("function"); fn && fn->is_object()) {
                  auto& f = fn->as_object();
                  if (auto* n = f.if_contains("name"); n && n->is_string()) call.name += std::string(n->as_string());
                  if (auto* a = f.if_contains("arguments"); a && a->is_string())
                    call.arguments += std::string(a->as_string());
                }
              }
            } else if (auto* content = d.if_contains("content"); content && content->is_string() &&
                                                                   !content->as_string().empty()) {
              co_await push_llm_text(std::string(content->as_string()));
            }
          }
        },
        Seconds(30), Seconds(openai_options_.stream_idle_timeout_secs));
  } catch (...) {
    error = std::current_exception();
  }
  if (error && is_cancellation(error)) std::rethrow_exception(error);
  if (usage) co_await start_llm_usage_metrics(*usage);

  if (error) {
    if (extract_http_status_code(error) == 408 || classify_http_exception(error) == ErrorCategory::Connectivity)
      co_await call_event_handler("on_completion_timeout");
    co_await push_error("LLM completion error: " + exception_message(error), error);
  } else if (!tool_calls.empty()) {
    std::vector<FunctionCallFromLLM> calls;
    for (auto& tc : tool_calls) {
      if (tc.name.empty()) continue;
      boost::system::error_code ec;
      auto args = json::parse(tc.arguments.empty() ? "{}" : tc.arguments, ec);
      if (ec || !args.is_object()) {
        logger::warning("{}: Failed to parse function call arguments: {}", name(), tc.arguments);
        continue;
      }
      calls.push_back({tc.name, tc.id, args.as_object(), context});
    }
    co_await run_function_calls(std::move(calls));
  }

  co_await stop_processing_metrics();
  co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
}

Awaitable<std::optional<std::string>> OpenAILLMService::run_inference(const LLMContext& context,
                                                                      InferenceOptions options) {
  auto resolved = co_await resolve_files(context);
  auto params = build_chat_completion_params(resolved, options);
  params["stream"] = false;
  params.erase("stream_options");
  auto res = co_await HttpClient::request("POST", openai_options_.base_url + "/chat/completions", request_headers(),
                                          json::serialize(params), Seconds(options.timeout_secs.value_or(DEFAULT_INFERENCE_TIMEOUT_SECS)));
  auto v = json::parse(res.body);
  auto& choices = v.as_object().at("choices").as_array();
  if (choices.empty()) co_return std::nullopt;
  auto* content = choices[0].as_object().at("message").as_object().if_contains("content");
  if (!content || !content->is_string()) co_return std::nullopt;
  co_return std::string(content->as_string());
}

Awaitable<StructuredInferenceResult> OpenAILLMService::run_structured_inference(const LLMContext& context,
                                                                                InferenceOptions options) {
  if (!options.response_schema) throw std::invalid_argument(name() + ": run_structured_inference needs a response_schema");
  auto resolved = co_await resolve_files(context);
  auto params = build_chat_completion_params(resolved, options);
  params["stream"] = false;
  params.erase("stream_options");
  auto url = openai_options_.base_url + "/chat/completions";
  auto body = json::serialize(params);
  HttpResponse res;
  bool timed_out = false;
  try {
    if (options.timeout_secs) {
      res = co_await wait_for(HttpClient::request("POST", url, request_headers(), body, Seconds(*options.timeout_secs)),
                              Seconds(*options.timeout_secs));
    } else {
      res = co_await HttpClient::request("POST", url, request_headers(), body, Seconds(options.timeout_secs.value_or(DEFAULT_INFERENCE_TIMEOUT_SECS)));
    }
  } catch (const TimeoutError&) {
    timed_out = true;
  }
  if (timed_out) throw std::runtime_error(name() + ": request timed out after " + std::to_string(*options.timeout_secs) + " s");

  boost::system::error_code ec;
  auto parsed_body = json::parse(res.body, ec);
  if (ec || !parsed_body.is_object()) throw std::runtime_error(name() + ": the response is not a JSON object");
  auto& root = parsed_body.as_object();
  StructuredInferenceResult out;
  out.headers = std::move(res.headers);
  if (auto* usage = root.if_contains("usage"); usage && usage->is_object()) out.usage = token_usage(usage->as_object());

  auto* choices = root.if_contains("choices");
  if (!choices || !choices->is_array() || choices->as_array().empty())
    throw std::runtime_error(name() + ": the response has no choices");
  auto* first = choices->as_array()[0].is_object() ? choices->as_array()[0].as_object().if_contains("message") : nullptr;
  if (!first || !first->is_object()) throw std::runtime_error(name() + ": unexpected response shape");
  auto& message = first->as_object();
  if (auto* refusal = message.if_contains("refusal"); refusal && refusal->is_string() && !refusal->as_string().empty())
    throw std::runtime_error(name() + ": the model refused: " + std::string(refusal->as_string()));
  auto* content = message.if_contains("content");
  if (!content || !content->is_string() || content->as_string().empty())
    throw std::runtime_error(name() + ": the response has no content");
  out.text = std::string(content->as_string());
  out.parsed = json::parse(out.text, ec);
  if (ec) throw std::runtime_error(name() + ": the response content is not valid JSON: " + ec.message());
  co_return out;
}

}  // namespace pipecat
