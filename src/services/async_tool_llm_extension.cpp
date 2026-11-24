#include "pipecat/services/async_tool_llm_extension.hpp"

#include "pipecat/processors/aggregators/async_tool_messages.hpp"
#include "pipecat/services/llm_service.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

const char* const ASYNC_TOOL_CANCELLATION_INSTRUCTIONS =
    "ASYNC TOOL CANCELLATION:\n"
    "Some of your tools keep running in the background after you have replied, and some of "
    "those can be stopped early.\n\n"
    "Work that can be stopped early has its own cancel tool, named for it: a running "
    "write_report call is stopped by cancel_write_report. Work with no such tool cannot be "
    "stopped and will finish on its own.\n\n"
    "When the user no longer wants a result you are still waiting on, call the corresponding "
    "cancel tool. Only the call stops the work: saying you cancelled it, or that you'll skip it, "
    "leaves it running and its result will still arrive and contradict you. So when the same turn "
    "also asks for something else, make the call and answer \xE2\x80\x94 don't just answer.\n\n"
    "Call the cancel tool with no arguments and it stops the one call that is running. If "
    "several calls of that same tool are running, it needs a tool_call_id to say which. Each "
    "call's id is already in the conversation: find the tool message that reported it running, "
    "which carries \"status\": \"running\", its \"tool_call_id\", and the arguments that call was "
    "given. Copy that id exactly as written; never invent or guess one.";

std::string cancel_tool_name(const std::string& function_name) { return CANCEL_TOOL_PREFIX + function_name; }

std::optional<std::string> AsyncToolLLMExtension::system_instruction() const {
  std::string out;
  if (!cancel_tool_names_.empty()) out = ASYNC_TOOL_CANCELLATION_INSTRUCTIONS;
  if (has_async_tools_) out += (out.empty() ? "" : "\n\n") + std::string(async_tool_messages::ASYNC_TOOL_INSTRUCTIONS);
  if (out.empty()) return std::nullopt;
  return out;
}

std::vector<FunctionSchema> AsyncToolLLMExtension::builtin_tools(const std::map<std::string, RegisteredTool>& registered) {
  // Reconciled from one reading of the registry, so the advertised set cannot drift from what is cancellable.
  has_async_tools_ = false;
  for (auto& [name, tool] : registered)
    if (!cancel_tool_names_.contains(name) && !tool.cancel_on_interruption) has_async_tools_ = true;

  std::vector<FunctionSchema> tools;
  std::set<std::string> advertised;
  for (auto& [target, tool] : registered) {
    if (target.empty() || !tool.cancellable_by_llm) continue;
    auto name = cancel_tool_name(target);
    if (registered.contains(name) && !cancel_tool_names_.contains(name)) {
      // Once per name: this runs before every inference.
      if (warned_collisions_.insert(name).second)
        logger::warning("'{}' is cancellable but its cancel tool can't be advertised: '{}' is already a tool of its "
                        "own. Rename one of them, or the LLM has no way to stop {}.",
                        target, name, target);
      continue;
    }
    FunctionSchema schema;
    schema.name = name;
    schema.description = "Stop a running " + target +
                         " call whose result is no longer needed \xE2\x80\x94 the user says to drop it, asks for "
                         "something that replaces it, or says something that makes the pending result stale. Call it "
                         "with no arguments to stop the one running call; only when several " +
                         target + " calls are running does it need a tool_call_id to say which.";
    schema.properties = json::object{
        {"tool_call_id",
         json::object{{"type", "string"},
                      {"description", "Which " + target +
                                          " call to stop. Needed only when several are running, and carried by the "
                                          "message in the conversation that reported each one running."}}}};
    schema.handler = [this](FunctionCallParams& p) { return cancel(p); };
    advertised.insert(name);
    tools.push_back(std::move(schema));
  }
  cancel_tool_names_ = std::move(advertised);
  return tools;
}

Awaitable<void> AsyncToolLLMExtension::cancel(FunctionCallParams& params) {
  // Which work to stop comes from the tool the model called; tool_call_id only picks between several calls.
  auto target = params.function_name.substr(std::string_view(CANCEL_TOOL_PREFIX).size());
  std::string tool_call_id;
  if (auto* id = params.arguments.if_contains("tool_call_id"); id && id->is_string()) tool_call_id = id->as_string();

  auto refuse = [&](const std::string& reason, json::value running = nullptr) -> Awaitable<void> {
    logger::debug("declining to cancel {}: {}", target, reason);
    json::object result{{"cancelled", nullptr}, {"reason", reason}};
    if (!running.is_null()) result["running"] = std::move(running);
    co_await params.result_callback(std::move(result), FunctionCallResultProperties{.run_llm = true});
  };

  std::vector<LLMService::RunningFunctionCall> candidates;
  for (auto& call : params.llm->running_function_calls())
    if (call.function_name == target && call.cancellable_by_llm) candidates.push_back(std::move(call));
  if (candidates.empty()) {
    co_await refuse("no " + target + " call is running");
    co_return;
  }
  const LLMService::RunningFunctionCall* match = nullptr;
  if (!tool_call_id.empty()) {
    for (auto& c : candidates)
      if (c.tool_call_id == tool_call_id) match = &c;
    if (!match) {
      co_await refuse("no running " + target + " call has that tool_call_id");
      co_return;
    }
  } else if (candidates.size() > 1) {
    // The refusal itself carries the ids: a model acts on what a refusal says far more readily than on a field beside it.
    std::string choices;
    json::array running;
    for (auto& c : candidates) {
      choices += (choices.empty() ? "" : "; ") + c.tool_call_id + " (called with " + json::serialize(c.arguments) + ")";
      running.push_back(json::object{{"tool_call_id", c.tool_call_id}, {"arguments", c.arguments}});
    }
    co_await refuse(std::to_string(candidates.size()) + " " + target + " calls are running: " + choices + ". Call " +
                        params.function_name + " again with tool_call_id set to the one to stop.",
                    std::move(running));
    co_return;
  } else {
    match = &candidates.front();
  }

  logger::debug("cancelling [{}:{}]", match->function_name, match->tool_call_id);
  auto id = match->tool_call_id;
  auto function_name = match->function_name;
  co_await params.llm->cancel_function_call(id, "User request");
  co_await params.result_callback(json::object{{"cancelled", id}, {"function_name", function_name}},
                                  FunctionCallResultProperties{.run_llm = true});
}

}  // namespace pipecat
