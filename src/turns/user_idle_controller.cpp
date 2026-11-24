#include "pipecat/turns/user_idle_controller.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

UserIdleController::UserIdleController(double user_idle_timeout, double user_waiting_timeout)
    : BaseObject("UserIdleController"),
      user_idle_timeout_(user_idle_timeout),
      user_waiting_timeout_(user_waiting_timeout) {
  register_event_handler("on_user_turn_idle", true);
  register_event_handler("on_user_waiting", true);
}

double UserIdleController::quiet_secs() const {
  return quiet_since_ ? std::chrono::duration<double>(Clock::now() - *quiet_since_).count() : 0.0;
}

Awaitable<void> UserIdleController::setup(const FrameProcessorSetup& setup) {
  co_await BaseObject::setup(*setup.task_manager);
}

Awaitable<void> UserIdleController::stop() { co_await cancel_timer(); }

Awaitable<void> UserIdleController::cleanup() {
  co_await BaseObject::cleanup();
  co_await stop();
}

Awaitable<void> UserIdleController::process_frame(FramePtr frame) {
  if (auto* u = frame_cast<UserIdleTimeoutUpdateFrame>(frame)) {
    user_idle_timeout_ = u->timeout;
    if (user_idle_timeout_ <= 0) {
      if (background_work_.empty()) co_await cancel_timer();
    } else if (waiting_for_user_ && background_work_.empty()) {
      // Apply now: restart a running timer, or arm one if idle detection was disabled.
      co_await start_idle_timer();
    }
  } else if (auto* w = frame_cast<UserWaitingTimeoutUpdateFrame>(frame)) {
    user_waiting_timeout_ = w->timeout;
    if (user_waiting_timeout_ <= 0) {
      if (!background_work_.empty()) co_await cancel_timer();
    } else if (quiet() && !background_work_.empty()) {
      co_await start_waiting_timer();
    }
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_speaking_ = false;
    // On an interruption this arrives while the user is still speaking; no timer then.
    if (user_turn_in_progress_) co_return;
    quiet_since_ = Clock::now();
    co_await start_after_bot_turn();
  } else if (is<BotStartedSpeakingFrame>(frame)) {
    bot_speaking_ = true;
    waiting_for_user_ = false;
    quiet_since_.reset();
    co_await cancel_timer();
  } else if (is<UserStartedSpeakingFrame>(frame)) {
    waiting_for_user_ = false;
    user_turn_in_progress_ = true;
    quiet_since_.reset();
    co_await cancel_timer();
  } else if (is<UserStoppedSpeakingFrame>(frame)) {
    user_turn_in_progress_ = false;
    if (!bot_speaking_) quiet_since_ = Clock::now();
  } else if (auto* m = frame_cast<LLMMarkerResponseFrame>(frame); m && m->kind == "silent") {
    // A reply left unspoken ends its turn like speech would: the next interval gets a fresh decision.
    if (quiet()) co_await start_after_bot_turn();
  } else if (auto* s = frame_cast<FunctionCallsStartedFrame>(frame)) {
    waiting_for_user_ = false;
    for (auto& c : s->function_calls) function_calls_in_progress_.insert(c.tool_call_id);
    co_await cancel_timer();
  } else if (auto* r = frame_cast<FunctionCallResultFrame>(frame)) {
    // An async tool can report progress with intermediate results; only its final result settles the call.
    if (!r->properties || r->properties->is_final) co_await settle_function_call(r->tool_call_id);
  } else if (auto* c = frame_cast<FunctionCallCancelFrame>(frame)) {
    co_await settle_function_call(c->tool_call_id);
  } else if (auto* bs = frame_cast<BackgroundWorkStartedFrame>(frame)) {
    bool first = background_work_.empty();
    background_work_.insert(bs->work_id);
    // Background work starting in a quiet conversation: the user is waiting from now on.
    if (first && quiet()) {
      co_await cancel_timer();
      co_await start_waiting_timer();
    }
  } else if (auto* bf = frame_cast<BackgroundWorkFinishedFrame>(frame)) {
    background_work_.erase(bf->work_id);
    if (background_work_.empty() && quiet()) {
      // Nothing left to wait on: the user is idle from here.
      if (function_calls_in_progress_.empty()) waiting_for_user_ = true;
      co_await start_timer();
    }
  }
}

Awaitable<void> UserIdleController::wait_for_user() {
  if (quiet()) co_await start_after_bot_turn();
}

Awaitable<void> UserIdleController::start_after_bot_turn() {
  // A pending function call means its result will run the bot, so nobody is waiting for the user yet.
  // Tracked even with no timer armed, so a later timeout update can arm one.
  if (function_calls_in_progress_.empty()) waiting_for_user_ = true;
  co_await start_timer();
}

Awaitable<void> UserIdleController::settle_function_call(const std::string& tool_call_id) {
  // A call the controller did not see start settles nothing.
  if (function_calls_in_progress_.erase(tool_call_id) == 0) co_return;
  // The last call settling in a quiet conversation with background work in flight starts the waiting timer over.
  if (function_calls_in_progress_.empty() && !background_work_.empty() && quiet()) co_await start_waiting_timer();
}

Awaitable<void> UserIdleController::start_timer() {
  co_await cancel_timer();
  if (!background_work_.empty()) {
    co_await start_waiting_timer();
  } else if (function_calls_in_progress_.empty()) {
    co_await start_idle_timer();
  }
}

Awaitable<void> UserIdleController::start_idle_timer() {
  if (user_idle_timeout_ <= 0) co_return;
  co_await cancel_timer();
  timer_task_ = create_task(timer_expired(user_idle_timeout_, "on_user_turn_idle"), "idle_timer");
}

Awaitable<void> UserIdleController::start_waiting_timer() {
  if (user_waiting_timeout_ <= 0) co_return;
  co_await cancel_timer();
  timer_task_ = create_task(timer_expired(user_waiting_timeout_, "on_user_waiting"), "waiting_timer");
}

Awaitable<void> UserIdleController::cancel_timer() {
  if (timer_task_) co_await cancel_task(std::exchange(timer_task_, nullptr));
}

Awaitable<void> UserIdleController::timer_expired(double timeout, const char* event) {
  co_await sleep(Seconds(timeout));
  timer_task_ = nullptr;
  co_await call_event_handler(event);
}

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
