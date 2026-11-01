#include "pipecat/services/llm_service.hpp"

#include <format>
#include <set>

#include "pipecat/pipeline/worker.hpp"

namespace pipecat {

namespace json = boost::json;

LLMService::LLMService(json::object settings, LLMServiceOptions options, std::unique_ptr<BaseLLMAdapter> adapter,
                       const char* type_name)
    : AIService(std::move(settings), {.name = options.name}, type_name),
      options_(std::move(options)),
      adapter_(std::move(adapter)) {
  register_event_handler("on_function_calls_started");
  register_event_handler("on_function_calls_cancelled");
  register_event_handler("on_completion_timeout");
}

LLMService::~LLMService() = default;

void LLMService::append_system_instruction(const std::string& instruction) {
  if (options_.system_instruction && !options_.system_instruction->empty()) {
    *options_.system_instruction += "\n\n" + instruction;
  } else {
    options_.system_instruction = instruction;
  }
}

void LLMService::register_function(const std::string& function_name, FunctionCallHandler handler,
                                   bool cancel_on_interruption, std::optional<double> timeout_secs) {
  functions_[function_name] = {function_name, std::move(handler), cancel_on_interruption, timeout_secs, false};
}

void LLMService::unregister_function(const std::string& function_name) { functions_.erase(function_name); }

bool LLMService::has_function(const std::string& function_name) const {
  return functions_.contains(function_name) || functions_.contains("");
}

Awaitable<std::optional<std::string>> LLMService::run_inference(const LLMContext&) {
  throw std::runtime_error(name() + ": run_inference is not supported");
  co_return std::nullopt;
}

std::shared_ptr<ServiceMetadataFrame> LLMService::service_metadata_frame() {
  auto f = std::make_shared<LLMServiceMetadataFrame>();
  f->service_name = name();
  return f;
}

LLMInvocationParams LLMService::invocation_params(const LLMContext& context) const {
  return adapter_->get_llm_invocation_params(context, options_.system_instruction);
}

Awaitable<void> LLMService::process_frame(FramePtr frame, FrameDirection direction) {
  co_await AIService::process_frame(frame, direction);

  if (is<InterruptionFrame>(frame)) {
    co_await cancel_function_call_tasks([](const RunnerItem& r) { return r.item.cancel_on_interruption; },
                                        "interruption", false);
    co_await push_frame(frame, direction);
  } else if (auto* c = frame_cast<LLMConfigureOutputFrame>(frame)) {
    skip_tts_ = c->skip_tts;
  } else if (auto ctx = frame_ptr_cast<LLMContextFrame>(frame)) {
    co_await handle_context_frame(ctx);
  } else if (is<LLMUpdateSettingsFrame>(frame)) {
    auto* s = frame_cast<LLMUpdateSettingsFrame>(frame);
    if (s->service && s->service != this) co_await push_frame(frame, direction);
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
        functions_[t.name] = {t.name, t.handler, t.cancel_on_interruption, t.timeout_secs, true};
    }
  }
  std::erase_if(functions_, [&](const auto& kv) { return kv.second.from_context && !advertised.contains(kv.first); });
}

Awaitable<void> LLMService::push_frame(FramePtr frame, FrameDirection direction) {
  if (skip_tts_) {
    if (auto* t = frame_cast<LLMTextFrame>(frame)) t->skip_tts = skip_tts_;
    if (auto* s = frame_cast<LLMFullResponseStartFrame>(frame)) s->skip_tts = skip_tts_;
    if (auto* e = frame_cast<LLMFullResponseEndFrame>(frame)) e->skip_tts = skip_tts_;
  }
  co_await AIService::push_frame(frame, direction);
}

Awaitable<void> LLMService::push_llm_text(const std::string& text) {
  co_await push_frame(std::make_shared<LLMTextFrame>(text));
}

Awaitable<void> LLMService::cleanup() {
  co_await AIService::cleanup();
  for (auto& [_, entry] : std::map(function_call_tasks_)) co_await cancel_task(entry.first);
  function_call_tasks_.clear();
  if (sequential_runner_task_) co_await cancel_task(std::exchange(sequential_runner_task_, nullptr));
}

Awaitable<void> LLMService::run_function_calls(std::vector<FunctionCallFromLLM> function_calls) {
  if (function_calls.empty()) co_return;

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

  // Shared with the result callback, which a handler may keep and call later.
  struct CallState {
    Task timeout_task;
    std::optional<std::string> call_error;
  };
  auto state = std::make_shared<CallState>();
  auto timeout_secs = runner->item.timeout_secs ? runner->item.timeout_secs : options_.function_call_timeout_secs;

  FunctionCallResultCallback result_callback = [this, runner, state](
                                                   json::value result,
                                                   std::optional<FunctionCallResultProperties> properties) -> Awaitable<void> {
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
