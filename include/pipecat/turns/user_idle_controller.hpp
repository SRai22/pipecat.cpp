// Detects a conversation that has gone quiet: the user idle, or waiting on background work.
#pragma once

#include <chrono>
#include <optional>
#include <set>
#include <string>

#include "pipecat/frames/frames.hpp"
#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Times the silence after the bot finishes speaking and reports it as one of two events, told apart
/// by whether background work is in progress (announced by a `BackgroundWorkStartedFrame`, ended by a
/// `BackgroundWorkFinishedFrame` with the same `work_id`).
///
/// - No background work: the user is idle. After `user_idle_timeout` seconds, `on_user_turn_idle`.
/// - Background work in progress: the user is waiting on it. After `user_waiting_timeout` seconds,
///   `on_user_waiting`.
///
/// A synchronous function call is not background work: the idle timer does not run while one is pending.
/// Either timer starts on `BotStoppedSpeakingFrame` and is cancelled when someone speaks again. It
/// fires once per start; the bot speaking again, or an `LLMMarkerResponseFrame` of kind "silent",
/// starts it over. The timers are suppressed while a user turn is in progress.
///
/// Events (both synchronous, no arguments): on_user_turn_idle, on_user_waiting.
class UserIdleController : public BaseObject {
 public:
  explicit UserIdleController(double user_idle_timeout = 0, double user_waiting_timeout = 0);

  using BaseObject::setup;
  Awaitable<void> setup(const FrameProcessorSetup& setup);
  /// Stops the timer, so it cannot report a silence that only means the session is over.
  Awaitable<void> stop();
  Awaitable<void> cleanup() override;

  Awaitable<void> process_frame(FramePtr frame);

  /// Starts waiting for the user after a turn the bot will not answer (e.g. no transcript).
  Awaitable<void> wait_for_user();

  /// How long nothing has been said, in seconds; 0 while someone is speaking.
  double quiet_secs() const;
  /// Whether the bot has finished responding and is waiting for the user.
  bool waiting_for_user() const { return waiting_for_user_; }
  bool function_calls_in_progress() const { return !function_calls_in_progress_.empty(); }

 private:
  using Clock = std::chrono::steady_clock;

  bool quiet() const { return !bot_speaking_ && !user_turn_in_progress_; }
  Awaitable<void> start_after_bot_turn();
  Awaitable<void> settle_function_call(const std::string& tool_call_id);
  Awaitable<void> start_timer();
  Awaitable<void> start_idle_timer();
  Awaitable<void> start_waiting_timer();
  Awaitable<void> cancel_timer();
  Awaitable<void> timer_expired(double timeout, const char* event);

  double user_idle_timeout_;
  double user_waiting_timeout_;
  bool waiting_for_user_ = false;
  bool bot_speaking_ = false;
  bool user_turn_in_progress_ = false;
  std::set<std::string> function_calls_in_progress_;  // by tool call id
  std::set<std::string> background_work_;             // by work id
  Task timer_task_;
  std::optional<Clock::time_point> quiet_since_;
};

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
