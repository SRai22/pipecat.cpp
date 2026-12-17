#include "pipecat/services/llm_service.hpp"

#include <algorithm>
#include <format>
#include <set>
#include <stdexcept>
#include <typeinfo>

#include "pipecat/pipeline/worker.hpp"
#include "pipecat/services/async_tool_llm_extension.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

LLMService::LLMService(json::object settings, LLMServiceOptions options, std::unique_ptr<BaseLLMAdapter> adapter,
                       const char* type_name)
    : AIService(std::move(settings), {.name = options.name}, type_name),
      options_(std::move(options)),
      adapter_(std::move(adapter)) {
  register_event_handler("on_function_calls_started");
  register_event_handler("on_function_calls_cancelled");
  register_event_handler("on_completion_timeout");
  add_extension(std::make_shared<AsyncToolLLMExtension>());
  if (!options_.file_resolver) options_.file_resolver = std::make_shared<FileResolver>();
}

LLMService::~LLMService() = default;

void LLMService::append_system_instruction(const std::string& instruction) {
  if (options_.system_instruction && !options_.system_instruction->empty()) {
    *options_.system_instruction += "\n\n" + instruction;
  } else {
    options_.system_instruction = instruction;
  }
}

Awaitable<json::object> LLMService::update_settings(json::object delta) {
  if (auto* v = delta.if_contains("system_instruction")) {
    if (v->is_string())
      options_.system_instruction = std::string(v->as_string());
    else if (v->is_null())
      options_.system_instruction.reset();
    else
      logger::warning("{}: system_instruction must be a string or null", name());
    delta.erase("system_instruction");
  }
  co_return co_await AIService::update_settings(std::move(delta));
}

void LLMService::register_function(const std::string& function_name, FunctionCallHandler handler,
                                   bool cancel_on_interruption, std::optional<double> timeout_secs,
                                   bool cancellable_by_llm) {
  if (cancellable_by_llm && cancel_on_interruption) {
    // A synchronous call holds the LLM until it returns, so it is never running when the LLM could cancel it.
    logger::warning("{}: '{}' sets cancellable_by_llm with cancel_on_interruption; pair it with cancel_on_interruption=false",
                    name(), function_name);
  }
  functions_[function_name] = {function_name, std::move(handler), cancel_on_interruption, timeout_secs, false,
                               cancellable_by_llm};
}

void LLMService::unregister_function(const std::string& function_name) { functions_.erase(function_name); }

bool LLMService::has_function(const std::string& function_name) const {
  return functions_.contains(function_name) || functions_.contains("");
}

Awaitable<StructuredInferenceResult> LLMService::run_structured_inference(const LLMContext&, InferenceOptions) {
  throw std::logic_error(name() + ": run_structured_inference is not supported");
  co_return StructuredInferenceResult{};
}

Awaitable<std::optional<std::string>> LLMService::run_inference(const LLMContext&, InferenceOptions) {
  throw std::runtime_error(name() + ": run_inference is not supported");
  co_return std::nullopt;
}

std::shared_ptr<ServiceMetadataFrame> LLMService::service_metadata_frame() {
  auto f = std::make_shared<LLMServiceMetadataFrame>();
  f->service_name = name();
  return f;
}

std::optional<std::string> LLMService::composed_system_instruction() const {
  std::optional<std::string> composed = options_.system_instruction;
  auto append = [&](const std::optional<std::string>& part) {
    if (!part || part->empty()) return;
    composed = !composed || composed->empty() ? *part : *composed + "\n\n" + *part;
  };
  append(expression_instruction_);
  for (auto& e : extensions_) append(e->system_instruction());
  return composed;
}

bool LLMService::add_extension(std::shared_ptr<LLMExtension> extension) {
  if (!extension) return false;
  if (extension->service_) {
    logger::warning("{}: not attaching an extension that belongs to another service", name());
    return false;
  }
  for (auto& e : extensions_) {
    if (typeid(*e) == typeid(*extension)) {
      logger::warning("{}: already has a {}; the new one is not attached", name(), typeid(*extension).name());
      return false;
    }
  }
  extension->service_ = this;
  // The extension pushes from its own layer outward. Its position is looked up per push, since
  // extensions attached later may sit closer.
  LLMExtension* raw = extension.get();
  extension->push_ = [this, raw](FramePtr frame, FrameDirection direction) -> Awaitable<void> {
    auto it = std::ranges::find_if(extensions_, [&](auto& e) { return e.get() == raw; });
    co_await push_filtered(it == extensions_.end() ? 0 : static_cast<size_t>(it - extensions_.begin()) + 1,
                           std::move(frame), direction);
  };
  // Among equal orders the one attached earlier stays closer.
  auto at = std::ranges::upper_bound(extensions_, extension->order(), {}, [](auto& e) { return e->order(); });
  extensions_.insert(at, std::move(extension));
  return true;
}

void LLMService::handle_tts_metadata(const TTSMetadataFrame& frame) {
  tts_expression_ = frame.expression;
  if (!tagged_after_llm_)
    if (auto warning = expression_policy_warning(tts_expression_, *options_.expression_policy))
      logger::warning("{}: {}", name(), *warning);
  rebuild_expression_instruction();
}

void LLMService::rebuild_expression_instruction() {
  expression_instruction_ = expression_instructions(tagged_after_llm_ ? std::nullopt : tts_expression_,
                                                    *options_.expression_policy, perception_);
}

void LLMService::sync_extension_tools() {
  std::map<std::string, RegisteredTool> registered;
  for (auto& [name, item] : functions_) registered[name] = {item.cancel_on_interruption, item.cancellable_by_llm};
  std::map<std::string, FunctionSchema> wanted;
  for (auto& e : extensions_)
    for (auto& tool : e->builtin_tools(registered)) wanted[tool.name] = std::move(tool);

  for (auto it = builtin_tools_.begin(); it != builtin_tools_.end();) {
    if (wanted.contains(it->first)) {
      ++it;
    } else {
      functions_.erase(it->first);
      it = builtin_tools_.erase(it);
    }
  }
  for (auto& [tool_name, schema] : wanted) {
    if (builtin_tools_.contains(tool_name) || functions_.contains(tool_name) || !schema.handler) continue;
    functions_[tool_name] = {tool_name, schema.handler, schema.cancel_on_interruption, schema.timeout_secs, false, false};
    builtin_tools_[tool_name] = std::move(schema);
  }
}

LLMInvocationParams LLMService::invocation_params(const LLMContext& context,
                                                  const std::optional<std::string>& system_override) {
  sync_extension_tools();
  auto system = system_override ? system_override : composed_system_instruction();
  if (builtin_tools_.empty()) return adapter_->get_llm_invocation_params(context, system);
  // The built-in tools go to this inference only; the caller's context keeps its own.
  std::vector<FunctionSchema> standard;
  std::map<AdapterType, boost::json::array> custom;
  if (context.tools()) {
    standard = context.tools()->standard_tools();
    custom = context.tools()->custom_tools();
  }
  for (auto& [_, schema] : builtin_tools_) standard.push_back(schema);
  LLMContext offered(context.messages(), std::make_shared<ToolsSchema>(std::move(standard), std::move(custom)),
                     context.tool_choice());
  return adapter_->get_llm_invocation_params(offered, system);
}

Awaitable<LLMContext> LLMService::resolve_files(const LLMContext& context) {
  LLMContext out = context;  // copied up front: the caller's context may change while a file downloads
  auto& resolver = *options_.file_resolver;
  for (auto& message : out.mutable_messages()) {
    if (!message.is_object()) continue;
    auto* content = message.as_object().if_contains("content");
    if (!content || !content->is_array()) continue;
    for (auto& item : content->as_array()) {
      if (!item.is_object()) continue;
      auto* type = item.as_object().if_contains("type");
      if (!type || !type->is_string() || type->as_string() != "file_url") continue;
      auto file = item.as_object().at("file").as_object();
      std::string url(file.at("url").as_string());
      std::string mime(file.at("mime_type").as_string());
      if (adapter_->supports_file_url(url, mime)) {
        // The provider reads it, unless it is a web URL only this server can reach.
        bool web = starts_with(url, "http://") || starts_with(url, "https://");
        if (!web || co_await resolver.classify(url) == UrlReachability::Public) continue;
      }
      file["file_data"] = co_await resolver.ensure_data_url(url, mime);
      file.erase("url");
      json::object inlined;
      inlined["type"] = "file_base64";
      inlined["file"] = std::move(file);
      item = std::move(inlined);
    }
  }
  co_return out;
}

std::vector<LLMService::RunningFunctionCall> LLMService::running_function_calls() const {
  std::vector<RunningFunctionCall> out;
  for (auto& [id, entry] : function_call_tasks_) {
    auto& runner = *entry.second;
    out.push_back({runner.call.function_name, id, runner.call.arguments, runner.item.cancellable_by_llm});
  }
  return out;
}

Awaitable<bool> LLMService::cancel_function_call(const std::string& tool_call_id, const std::string& reason) {
  auto cancelled = co_await cancel_function_call_tasks(
      [&](const RunnerItem& r) { return r.call.tool_call_id == tool_call_id; }, reason, false);
  co_return !cancelled.empty();
}

Awaitable<std::vector<FunctionCallFromLLM>> LLMService::cancel_function_calls(const std::string& reason) {
  co_return co_await cancel_function_call_tasks([](const RunnerItem&) { return true; }, reason, false);
}

Awaitable<void> LLMService::process_frame(FramePtr frame, FrameDirection direction) {
  co_await AIService::process_frame(frame, direction);
  // Outside in: the extension farthest from the service sees the frame first.
  {
    auto layers = extensions_;
    for (auto it = layers.rbegin(); it != layers.rend(); ++it) co_await (*it)->process_frame(frame, direction);
  }

  if (options_.expression_policy) {
    if (auto* tts_metadata = frame_cast<TTSMetadataFrame>(frame)) {
      handle_tts_metadata(*tts_metadata);
    } else if (auto* perceived = frame_cast<PerceptionMetadataFrame>(frame)) {
      perception_ = perceived->perception;
      rebuild_expression_instruction();
    } else if (is<ExpressionMetadataFrame>(frame)) {
      tagged_after_llm_ = true;
      rebuild_expression_instruction();
    }
  }

  if (is<InterruptionFrame>(frame)) {
    co_await cancel_function_call_tasks([](const RunnerItem& r) { return r.item.cancel_on_interruption; },
                                        "interruption", false);
    co_await push_frame(frame, direction);
  } else if (auto request = frame_ptr_cast<LLMContextSummaryRequestFrame>(frame)) {
    logger::debug("{}: Processing summarization request {}", name(), request->request_id);
    // A background task, so the summary doesn't block the pipeline.
    if (summary_task_) co_await cancel_task(std::exchange(summary_task_, nullptr));
    summary_task_ = create_task(generate_summary_task(request), "summary");
  } else if (is<UserTurnResponseCancelFrame>(frame)) {
    co_await handle_user_turn_response_cancel();
    co_await push_frame(frame, direction);
  } else if (is<UserTurnResponseCancelFrame>(frame)) {
    co_await handle_user_turn_response_cancel();
    co_await push_frame(frame, direction);
  } else if (auto* c = frame_cast<LLMConfigureOutputFrame>(frame)) {
    skip_tts_ = c->skip_tts;
  } else if (auto ctx = frame_ptr_cast<LLMContextFrame>(frame)) {
    co_await handle_context_frame(ctx);
  } else if (is<LLMUpdateSettingsFrame>(frame)) {
    auto* s = frame_cast<LLMUpdateSettingsFrame>(frame);
    if (s->service && s->service != this) {
      co_await push_frame(frame, direction);
    } else {
      for (auto& make : s->extensions)
        if (auto e = make()) add_extension(std::move(e));
    }
  } else if (is<StartFrame>(frame)) {
    if (!options_.run_in_parallel && !sequential_runner_task_)
      sequential_runner_task_ = create_task(sequential_runner_handler(), "sequential_runner");
    co_await push_frame(frame, direction);
  } else if (is_any<EndFrame, CancelFrame>(frame)) {
    if (sequential_runner_task_) co_await cancel_task(std::exchange(sequential_runner_task_, nullptr));
    co_await push_frame(frame, direction);
  } else {
    co_await push_frame(frame, direction);
  }
}

Awaitable<void> LLMService::handle_context_frame(std::shared_ptr<LLMContextFrame> frame) {
  if (!frame->context) co_return;
  // Before the subclass starts the completion, so the gate knows what this inference answers.
  speculation_gate_.begin_speculation(frame->speculation);
  sync_registered_tool_handlers(frame->context->tools());
  co_await process_context(frame->context);
}

void LLMService::sync_registered_tool_handlers(const std::shared_ptr<ToolsSchema>& tools) {
  // Tools that carry a handler are registered automatically; ones that left
  // the context are unregistered again.
  std::set<std::string> advertised;
  if (tools) {
    for (auto& t : tools->standard_tools()) {
      if (!t.handler) continue;
      advertised.insert(t.name);
      auto it = functions_.find(t.name);
      if (it == functions_.end() || it->second.from_context)
        functions_[t.name] = {t.name, t.handler, t.cancel_on_interruption, t.timeout_secs, true, t.cancellable_by_llm};
    }
  }
  std::erase_if(functions_, [&](const auto& kv) { return kv.second.from_context && !advertised.contains(kv.first); });
}

Awaitable<void> LLMService::push_frame(FramePtr frame, FrameDirection direction) {
  co_await push_filtered(0, std::move(frame), direction);
}

Awaitable<void> LLMService::push_filtered(size_t first, FramePtr frame, FrameDirection direction) {
  // Depth first: each frame a layer returns goes through the remaining layers and out before the next.
  if (first >= extensions_.size()) {
    co_await push_out(std::move(frame), direction);
    co_return;
  }
  auto layer = extensions_[first];
  auto out = co_await layer->filter_push_frame(std::move(frame), direction);
  for (auto& f : out) co_await push_filtered(first + 1, std::move(f), direction);
}

Awaitable<void> LLMService::push_out(FramePtr frame, FrameDirection direction) {
  if (skip_tts_) {
    if (auto* t = frame_cast<LLMTextFrame>(frame)) t->skip_tts = skip_tts_;
    if (auto* s = frame_cast<LLMFullResponseStartFrame>(frame)) s->skip_tts = skip_tts_;
    if (auto* e = frame_cast<LLMFullResponseEndFrame>(frame)) e->skip_tts = skip_tts_;
  }
  // The gate decides synchronously, so its verdict can't be torn by another task
  // pushing at the same time; what it returns is pushed past it.
  for (auto& [gated, gated_direction] : speculation_gate_.process(frame, direction))
    co_await AIService::push_frame(gated, gated_direction);
}

Awaitable<std::pair<std::string, int>> LLMService::generate_summary(const LLMContextSummaryRequestFrame& frame) {
  auto selected = context_summarization::get_messages_to_summarize(*frame.context, frame.min_messages_to_keep);
  if (selected.messages.empty()) throw std::runtime_error("No messages to summarize");
  logger::debug("{}: Generating summary for {} messages (index 0 to {}), target_context_tokens={}", name(),
                selected.messages.size(), selected.last_summarized_index, frame.target_context_tokens);
  LLMContext summary_context(json::array{json::object{
      {"role", "user"},
      {"content", "Conversation history:\n" + context_summarization::format_messages_for_summary(selected.messages)}}});
  auto text = co_await run_inference(summary_context, {frame.target_context_tokens, frame.summarization_prompt});
  if (!text || trim(*text).empty()) throw std::runtime_error("LLM returned empty summary");
  auto summary = trim(*text);
  logger::info("{}: Generated summary of {} characters for {} messages", name(), summary.size(),
               selected.messages.size());
  co_return std::make_pair(summary, selected.last_summarized_index);
}

Awaitable<void> LLMService::generate_summary_task(std::shared_ptr<LLMContextSummaryRequestFrame> frame) {
  std::string summary;
  int last_index = -1;
  std::optional<std::string> error;
  double timeout = frame->summarization_timeout.value_or(DEFAULT_SUMMARIZATION_TIMEOUT);
  std::exception_ptr failure;
  try {
    std::tie(summary, last_index) = co_await wait_for(generate_summary(*frame), Seconds(timeout));
  } catch (const TimeoutError&) {
    error = std::format("Context summarization timed out after {}s", timeout);
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure) {
    if (is_cancellation(failure)) std::rethrow_exception(failure);
    error = "Error generating context summary: " + exception_message(failure);
  }
  if (error) co_await push_error(*error, failure);
  co_await broadcast_frame([&]() -> FramePtr {
    auto f = std::make_shared<LLMContextSummaryResultFrame>();
    f->request_id = frame->request_id;
    f->summary = summary;
    f->last_summarized_index = last_index;
    f->error = error;
    return f;
  });
  summary_task_ = nullptr;
}

Awaitable<void> LLMService::handle_user_turn_response_cancel() {
  // Runs before the frame reaches the gate, which is what clears the speculation.
  if (!speculation_gate_.is_speculating()) co_return;
  logger::debug("{}: eager end of turn withdrawn, stopping the speculative inference", name());
  // Unlike an interruption this leaves the turn open: the bot never spoke.
  co_await start_interruption();
  co_await stop_all_metrics();
}

bool LLMService::reports_ttfat() {
  if (!reports_ttfat_) {
    auto metadata = std::dynamic_pointer_cast<LLMServiceMetadataFrame>(service_metadata_frame());
    reports_ttfat_ = !(metadata && metadata->is_realtime_service);
  }
  return *reports_ttfat_;
}

Awaitable<void> LLMService::push_llm_text(const std::string& text) {
  // Measured before any extension filters the text, which can hold it back or drop it: neither says anything
  // about how fast the model answered.
  if (reports_ttfat()) co_await stop_ttfat_metrics();
  co_await push_frame(std::make_shared<LLMTextFrame>(text));
}

Awaitable<void> LLMService::cleanup() {
  callbacks_alive_ = std::make_shared<char>();
  co_await AIService::cleanup();
  for (auto& [_, entry] : std::map(function_call_tasks_)) co_await cancel_task(entry.first);
  function_call_tasks_.clear();
  if (sequential_runner_task_) co_await cancel_task(std::exchange(sequential_runner_task_, nullptr));
  if (summary_task_) co_await cancel_task(std::exchange(summary_task_, nullptr));
}

Awaitable<void> LLMService::run_function_calls(std::vector<FunctionCallFromLLM> function_calls) {
  if (function_calls.empty()) co_return;

  if (speculation_gate_.is_speculating()) {
    // Tools run inside the service, so no downstream gate can undo their side effects
    // if the speculation is discarded. Withdraw it; the inference for the committed
    // transcript runs the call.
    logger::debug("{}: speculative inference wants a tool call, cancelling it", name());
    co_await broadcast_frame<UserTurnResponseCancelFrame>();
    co_return;
  }

  co_await call_event_handler("on_function_calls_started", function_calls);
  co_await broadcast_frame([&]() -> FramePtr {
    auto f = std::make_shared<FunctionCallsStartedFrame>();
    f->function_calls = function_calls;
    return f;
  });

  std::optional<std::string> group_id;
  if (options_.group_parallel_tools && options_.run_in_parallel) group_id = std::format("group-{}", obj_id());

  for (auto& call : function_calls) {
    auto runner = std::make_shared<RunnerItem>();
    runner->call = call;
    runner->group_id = group_id;
    if (auto it = functions_.find(call.function_name); it != functions_.end()) {
      runner->item = it->second;
    } else if (auto any = functions_.find(""); any != functions_.end()) {
      runner->item = any->second;
    } else {
      logger::warning("{}: function '{}' is not registered", name(), call.function_name);
      runner->item = {call.function_name,
                      [](FunctionCallParams& p) -> Awaitable<void> {
                        co_await p.result_callback(json::string("Function `" + p.function_name + "` is not available."),
                                                   std::nullopt);
                      },
                      true, std::nullopt, false};
    }
    if (options_.run_in_parallel) {
      auto task = create_task(run_function_call(runner), "function_call::" + call.tool_call_id);
      function_call_tasks_[call.tool_call_id] = {task, runner};
    } else {
      sequential_queue_.put_nowait(runner);
    }
  }
}

Awaitable<void> LLMService::sequential_runner_handler() {
  while (true) {
    auto runner = co_await sequential_queue_.get();
    // Each call runs in a task of its own, so it can be cancelled.
    auto task = create_task(run_function_call(runner), "function_call::" + runner->call.tool_call_id);
    function_call_tasks_[runner->call.tool_call_id] = {task, runner};
    co_await wait_task(task);
  }
}

Awaitable<void> LLMService::run_function_call(std::shared_ptr<RunnerItem> runner) {
  auto& call = runner->call;
  logger::debug("{} Calling function [{}:{}] with arguments {}", name(), call.function_name, call.tool_call_id,
                json::serialize(call.arguments));

  co_await broadcast_frame([&]() -> FramePtr {
    auto f = std::make_shared<FunctionCallInProgressFrame>();
    f->function_name = call.function_name;
    f->tool_call_id = call.tool_call_id;
    f->arguments = call.arguments;
    f->cancel_on_interruption = runner->item.cancel_on_interruption;
    f->group_id = runner->group_id;
    return f;
  });
  // An async call is background work: the pipeline is told when it starts and when it settles.
  if (!runner->item.cancel_on_interruption) {
    co_await broadcast_frame([&]() -> FramePtr {
      auto f = std::make_shared<BackgroundWorkStartedFrame>();
      f->work_id = call.tool_call_id;
      return f;
    });
  }

  // Shared with the result callback, which a handler may keep and call later.
  struct CallState {
    Task timeout_task;
    std::optional<std::string> call_error;
  };
  auto state = std::make_shared<CallState>();
  auto timeout_secs = runner->item.timeout_secs ? runner->item.timeout_secs : options_.function_call_timeout_secs;

  FunctionCallResultCallback result_callback = [this, alive = std::weak_ptr<char>(callbacks_alive_), runner, state](
                                                   json::value result,
                                                   std::optional<FunctionCallResultProperties> properties) -> Awaitable<void> {
    if (alive.expired()) {
      logger::warning("Ignoring result for function call [{}:{}]: the LLM service has been cleaned up",
                      runner->call.function_name, runner->call.tool_call_id);
      co_return;
    }
    bool is_final = properties ? properties->is_final : true;
    if (!is_final && runner->item.cancel_on_interruption) {
      logger::warning("{} result_callback called with is_final=false on sync function call [{}:{}]", name(),
                      runner->call.function_name, runner->call.tool_call_id);
      co_return;
    }
    if (runner->settled) {
      logger::warning("{} Ignoring result for function call [{}:{}]: the call has already finished", name(),
                      runner->call.function_name, runner->call.tool_call_id);
      co_return;
    }
    if (is_final) {
      runner->settled = true;
      if (state->timeout_task && !state->timeout_task->done) co_await cancel_task(state->timeout_task);
    }
    co_await broadcast_frame([&]() -> FramePtr {
      auto f = std::make_shared<FunctionCallResultFrame>();
      f->function_name = runner->call.function_name;
      f->tool_call_id = runner->call.tool_call_id;
      f->arguments = runner->call.arguments;
      f->result = result;
      f->properties = properties;
      f->error = state->call_error;
      return f;
    });
    if (is_final && !runner->item.cancel_on_interruption) {
      co_await broadcast_frame([&]() -> FramePtr {
        auto f = std::make_shared<BackgroundWorkFinishedFrame>();
        f->work_id = runner->call.tool_call_id;
        return f;
      });
    }
  };

  if (timeout_secs) {
    auto handler = [](LLMService* self, std::shared_ptr<RunnerItem> runner, double secs) -> Awaitable<void> {
      co_await sleep(Seconds(secs));
      logger::warning("{} Function call [{}:{}] timed out after {} seconds and is being cancelled.", self->name(),
                      runner->call.function_name, runner->call.tool_call_id, secs);
      runner->settled = true;
      self->create_task(self->timeout_function_call(runner), "timeout_function_call");
    };
    state->timeout_task = create_task(handler(this, runner, *timeout_secs), "function_call_timeout");
  }

  FunctionCallParams params{call.function_name, call.tool_call_id, call.arguments, this, call.context,
                            is_set_up() ? processor_setup().pipeline_worker : nullptr, result_callback};
  std::exception_ptr error;
  try {
    co_await runner->item.handler(params);
  } catch (...) {
    error = std::current_exception();
  }
  if (error && is_cancellation(error)) {
    runner->settled = true;
    request_cancel(state->timeout_task);
    std::rethrow_exception(error);
  }
  if (error) {
    co_await push_error(std::format("Error executing function call [{}]: {}", call.function_name, exception_message(error)),
                        error, false, ErrorCategory::Application);
    state->call_error = exception_message(error);
    co_await result_callback(json::string(std::format(FUNCTION_CALL_ERROR_MESSAGE_TEMPLATE, call.function_name)),
                             std::nullopt);
  }
  if (state->timeout_task && !state->timeout_task->done) co_await cancel_task(state->timeout_task);
  function_call_tasks_.erase(call.tool_call_id);
}

Awaitable<void> LLMService::broadcast_function_call_cancelled(const RunnerItem& runner, bool run_llm) {
  co_await broadcast_frame([&]() -> FramePtr {
    auto f = std::make_shared<FunctionCallCancelFrame>();
    f->function_name = runner.call.function_name;
    f->tool_call_id = runner.call.tool_call_id;
    f->run_llm = run_llm;
    return f;
  });
  if (!runner.item.cancel_on_interruption) {
    co_await broadcast_frame([&]() -> FramePtr {
      auto f = std::make_shared<BackgroundWorkFinishedFrame>();
      f->work_id = runner.call.tool_call_id;
      return f;
    });
  }
}

Awaitable<std::vector<FunctionCallFromLLM>> LLMService::cancel_function_call_tasks(
    const std::function<bool(const RunnerItem&)>& predicate, const std::string& reason, bool run_llm) {
  std::vector<FunctionCallFromLLM> cancelled;
  for (auto& [id, entry] : std::map(function_call_tasks_)) {
    auto& [task, runner] = entry;
    if (!predicate(*runner)) continue;
    logger::debug("{} Cancelling function call [{}:{}] ({})...", name(), runner->call.function_name, id, reason);
    runner->settled = true;
    function_call_tasks_.erase(id);
    if (task) co_await cancel_task(task);
    co_await broadcast_function_call_cancelled(*runner, run_llm);
    cancelled.push_back(runner->call);
  }
  if (!cancelled.empty()) co_await call_event_handler("on_function_calls_cancelled", cancelled);
  co_return cancelled;
}

Awaitable<void> LLMService::timeout_function_call(std::shared_ptr<RunnerItem> runner) {
  auto id = runner->call.tool_call_id;
  auto cancelled =
      co_await cancel_function_call_tasks([&](const RunnerItem& r) { return r.call.tool_call_id == id; }, "timeout", true);
  if (!cancelled.empty()) co_return;
  co_await broadcast_function_call_cancelled(*runner, true);
  std::vector<FunctionCallFromLLM> cancelled_calls{runner->call};
  co_await call_event_handler("on_function_calls_cancelled", cancelled_calls);
}

}  // namespace pipecat
