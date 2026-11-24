#include "pipecat/observers/function_call_observer.hpp"

#include <chrono>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

double system_seconds() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::optional<double> take(std::map<std::string, double>& map, const std::string& key) {
  auto it = map.find(key);
  if (it == map.end()) return std::nullopt;
  double v = it->second;
  map.erase(it);
  return v;
}

}  // namespace

const char* to_string(FunctionCallEventKind kind) {
  switch (kind) {
    case FunctionCallEventKind::Started: return "function_call_started";
    case FunctionCallEventKind::InProgress: return "function_call_in_progress";
    case FunctionCallEventKind::Completed: return "function_call_completed";
    case FunctionCallEventKind::Failed: return "function_call_failed";
    case FunctionCallEventKind::TimedOut: return "function_call_timed_out";
    case FunctionCallEventKind::Cancelled: return "function_call_cancelled";
  }
  return "";
}

FunctionCallObserver::FunctionCallObserver(bool include_arguments, bool include_results,
                                           std::function<double()> time_source)
    : BaseObserver(default_object_name("FunctionCallObserver"), false),
      include_arguments_(include_arguments),
      include_results_(include_results),
      now_(time_source ? std::move(time_source) : system_seconds) {
  register_event_handler("on_function_call_event");
}

Awaitable<void> FunctionCallObserver::on_push_frame(const FramePushed& data) {
  // These frames are broadcast, arriving as two frames each pushed for the first time once: read the
  // downstream one.
  if (data.frame->broadcast_sibling_id && data.direction != FrameDirection::Downstream) co_return;
  for (auto& event : as_events(data.frame)) co_await call_event_handler("on_function_call_event", std::move(event));
}

std::vector<FunctionCallEvent> FunctionCallObserver::as_events(const FramePtr& frame) {
  if (auto* started = frame_cast<FunctionCallsStartedFrame>(frame)) {
    double at = now_();
    std::vector<FunctionCallEvent> events;
    for (auto& call : started->function_calls) {
      started_at_[call.tool_call_id] = at;
      FunctionCallEvent e;
      e.kind = FunctionCallEventKind::Started;
      e.function_name = call.function_name;
      e.tool_call_id = call.tool_call_id;
      e.timestamp = at;
      if (include_arguments_) e.arguments = boost::json::value(call.arguments);
      events.push_back(std::move(e));
    }
    return events;
  }
  if (auto* progress = frame_cast<FunctionCallInProgressFrame>(frame)) {
    double at = now_();
    in_progress_at_[progress->tool_call_id] = at;
    FunctionCallEvent e;
    e.kind = FunctionCallEventKind::InProgress;
    e.function_name = progress->function_name;
    e.tool_call_id = progress->tool_call_id;
    e.timestamp = at;
    e.group_id = progress->group_id;
    // A call that survives an interruption is one the conversation was never waiting on.
    e.blocking = progress->cancel_on_interruption;
    if (include_arguments_) e.arguments = progress->arguments;
    e.started_at = take(started_at_, progress->tool_call_id);
    return {std::move(e)};
  }
  if (auto* result = frame_cast<FunctionCallResultFrame>(frame)) {
    // A call that doesn't block may report progress before it is done; only its final result settles it.
    if (result->properties && !result->properties->is_final) return {};
    const bool failed = result->error && !result->error->empty();
    return settles(failed ? FunctionCallEventKind::Failed : FunctionCallEventKind::Completed, result->function_name,
                   result->tool_call_id,
                   include_results_ && !failed ? std::optional<boost::json::value>(result->result) : std::nullopt,
                   failed ? result->error : std::nullopt);
  }
  if (auto* cancel = frame_cast<FunctionCallCancelFrame>(frame)) {
    // Inference is asked for by the deadline that settled the call, and by nothing else that cancels one.
    return settles(cancel->run_llm ? FunctionCallEventKind::TimedOut : FunctionCallEventKind::Cancelled,
                   cancel->function_name, cancel->tool_call_id);
  }
  return {};
}

std::vector<FunctionCallEvent> FunctionCallObserver::settles(FunctionCallEventKind kind,
                                                             const std::string& function_name,
                                                             const std::string& tool_call_id,
                                                             std::optional<boost::json::value> result,
                                                             std::optional<std::string> error) {
  // A call that began before the observer was watching settles without that moment rather than borrowing
  // one from another call.
  started_at_.erase(tool_call_id);
  FunctionCallEvent e;
  e.kind = kind;
  e.function_name = function_name;
  e.tool_call_id = tool_call_id;
  e.timestamp = now_();
  e.in_progress_at = take(in_progress_at_, tool_call_id);
  e.result = std::move(result);
  e.error = std::move(error);
  return {std::move(e)};
}

}  // namespace pipecat
