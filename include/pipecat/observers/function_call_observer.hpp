// Observer reporting the function calls a conversation makes.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Where a function call has got to. A call starts when the LLM asks for it and is in progress once it
/// runs (two moments: calls can wait their turn, and one still waiting when the conversation moves on never
/// runs). It settles by returning, raising, running past its deadline, or being cancelled.
enum class FunctionCallEventKind { Started, InProgress, Completed, Failed, TimedOut, Cancelled };

/// "function_call_started", "function_call_in_progress", "function_call_completed", "function_call_failed",
/// "function_call_timed_out" or "function_call_cancelled".
const char* to_string(FunctionCallEventKind kind);

/// One moment in the life of a function call. The moments that open a call describe it; the one that
/// settles it describes what became of it.
struct FunctionCallEvent {
  FunctionCallEventKind kind = FunctionCallEventKind::Started;
  std::string function_name;
  /// The LLM's identifier for this call, unique within a conversation.
  std::string tool_call_id;
  /// Unix timestamp of the moment, in seconds.
  double timestamp = 0;
  /// The calls the LLM asked for in one response, which run together. Set when the call goes in progress.
  std::optional<std::string> group_id;
  /// Whether the conversation waited for the call. Set when the call goes in progress.
  std::optional<bool> blocking;
  /// What the LLM passed to the function, when the observer reports arguments (set at start and in progress).
  std::optional<boost::json::value> arguments;
  /// When the call started; set on the in-progress moment.
  std::optional<double> started_at;
  /// When the call went in progress; set on the moment that settles it.
  std::optional<double> in_progress_at;
  /// What the handler returned, when the observer reports results.
  std::optional<boost::json::value> result;
  /// What went wrong, on a call whose handler raised.
  std::optional<std::string> error;
};

/// Reports each function call a conversation makes, at each moment it reaches. Arguments travel by default
/// (small, and the reason a call is worth reading); results do not (whatever a provider returned).
///
/// Events: on_function_call_event(FunctionCallEvent)
class FunctionCallObserver : public BaseObserver {
 public:
  explicit FunctionCallObserver(bool include_arguments = true, bool include_results = false,
                                std::function<double()> time_source = {});

  Awaitable<void> on_push_frame(const FramePushed& data) override;

 private:
  std::vector<FunctionCallEvent> as_events(const FramePtr& frame);
  std::vector<FunctionCallEvent> settles(FunctionCallEventKind kind, const std::string& function_name,
                                         const std::string& tool_call_id,
                                         std::optional<boost::json::value> result = {},
                                         std::optional<std::string> error = {});

  bool include_arguments_;
  bool include_results_;
  std::function<double()> now_;
  // When each call started and went in progress, so the moment that follows can carry it.
  std::map<std::string, double> started_at_;
  std::map<std::string, double> in_progress_at_;
};

}  // namespace pipecat
