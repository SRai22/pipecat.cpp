#include "pipecat/turns/user_turn_controller.hpp"

#include <algorithm>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

UserTurnController::UserTurnController(UserTurnStrategies strategies, double user_turn_stop_timeout)
    : BaseObject(default_object_name("UserTurnController")),
      strategies_(std::move(strategies)),
      user_turn_stop_timeout_(user_turn_stop_timeout) {
  strategies_.apply_defaults();
}

bool UserTurnController::resolves_proposed_turn_start_frames() const {
  return std::ranges::any_of(strategies_.start, [](auto& s) { return s->resolves_proposed_turn_start_frames(); });
}

bool UserTurnController::resolves_proposed_turn_stop_frames() const {
  return std::ranges::any_of(strategies_.stop, [](auto& s) { return s->resolves_proposed_turn_stop_frames(); });
}

Awaitable<void> UserTurnController::setup(const FrameProcessorSetup& setup) {
  co_await BaseObject::setup(*setup.task_manager);
  setup_ = setup;
  co_await setup_strategies();
}

Awaitable<void> UserTurnController::start() {
  if (!stop_timeout_task_ && user_turn_stop_timeout_ > 0)
    stop_timeout_task_ = create_task(stop_timeout_handler(), "user_turn_stop_timeout");
  co_return;
}

Awaitable<void> UserTurnController::stop() {
  if (stop_timeout_task_) co_await cancel_task(std::exchange(stop_timeout_task_, nullptr));
}

Awaitable<void> UserTurnController::cleanup() {
  co_await BaseObject::cleanup();
  co_await stop();
  co_await cleanup_strategies();
}

Awaitable<void> UserTurnController::update_strategies(UserTurnStrategies strategies) {
  co_await cleanup_strategies();
  strategies_ = std::move(strategies);
  strategies_.apply_defaults();
  start_decisions_.clear();
  stop_decisions_.clear();
  if (setup_) co_await setup_strategies();
}

Awaitable<void> UserTurnController::setup_strategies() {
  for (auto& s : strategies_.start) {
    co_await s->setup(*setup_);
    s->set_listener(this);
  }
  for (auto& s : strategies_.stop) {
    co_await s->setup(*setup_);
    s->set_listener(this);
  }
}

Awaitable<void> UserTurnController::cleanup_strategies() {
  for (auto& s : strategies_.start) {
    s->set_listener(nullptr);
    co_await s->cleanup();
  }
  for (auto& s : strategies_.stop) {
    s->set_listener(nullptr);
    co_await s->cleanup();
  }
}

Awaitable<void> UserTurnController::process_frame(FramePtr frame) {
  if (is<UserTurnResponseCancelFrame>(frame)) {
    co_await handle_user_turn_response_cancel();
  } else if (is_any<UserStartedSpeakingFrame, ProposedUserStartedSpeakingFrame, VADUserStartedSpeakingFrame>(frame)) {
    co_await handle_speech_started();
    stop_timeout_event_.set();
  } else if (is_any<UserStoppedSpeakingFrame, ProposedUserStoppedSpeakingFrame, VADUserStoppedSpeakingFrame>(frame)) {
    user_speaking_ = false;
    stop_timeout_event_.set();
    co_await end_user_turn_if_decided();
  } else if (is_any<TranscriptionFrame, InterimTranscriptionFrame>(frame)) {
    stop_timeout_event_.set();
  }

  // Copies: a strategy decision may replace the strategies.
  auto start = strategies_.start;
  for (auto& s : start) co_await s->process_frame(frame);
  auto stop = strategies_.stop;
  for (auto& s : stop) co_await s->process_frame(frame);
}

Awaitable<void> UserTurnController::handle_speech_started() {
  // Speaking again after stopping, or after the turn's inference ran, resumes the turn.
  bool resumed = user_turn_ && (!user_speaking_ || inference_triggered());
  UserTurnResumedParams params{enable_interruptions_, inference_triggered()};
  user_speaking_ = true;
  stop_decisions_.clear();
  inference_ = Inference::None;
  if (resumed && listener_) co_await listener_->on_user_turn_resumed(params);
}

Awaitable<void> UserTurnController::on_strategy_push_frame(FramePtr frame, FrameDirection direction) {
  if (listener_) co_await listener_->on_controller_push_frame(std::move(frame), direction);
}

Awaitable<void> UserTurnController::on_strategy_broadcast_frame(std::function<FramePtr()> make) {
  if (listener_) co_await listener_->on_controller_broadcast_frame(std::move(make));
}

Awaitable<void> UserTurnController::on_reset_aggregation(BaseUserTurnStartStrategy* strategy) {
  if (listener_) co_await listener_->on_reset_aggregation(strategy);
}

Awaitable<void> UserTurnController::on_user_turn_started(BaseUserTurnStartStrategy* strategy,
                                                         UserTurnStartedParams params) {
  if (strategies_.start_mode == StrategyMode::First) {
    co_await trigger_user_turn_start(strategy, params);
    co_return;
  }
  if (user_turn_) co_return;
  if (std::ranges::none_of(start_decisions_, [&](auto& d) { return d.first == strategy; }))
    start_decisions_.emplace_back(strategy, params);
  if (start_decisions_.size() == strategies_.start.size()) {
    UserTurnStartedParams all;
    for (auto& [_, p] : start_decisions_) {
      all.enable_interruptions = all.enable_interruptions && p.enable_interruptions;
      all.enable_user_speaking_frames = all.enable_user_speaking_frames && p.enable_user_speaking_frames;
    }
    co_await trigger_user_turn_start(strategy, all);
  }
}

Awaitable<void> UserTurnController::trigger_user_turn_start(BaseUserTurnStartStrategy* strategy,
                                                            UserTurnStartedParams params) {
  if (user_turn_) co_return;
  user_turn_ = true;
  start_decisions_.clear();
  stop_timeout_event_.set();
  enable_interruptions_ = params.enable_interruptions;
  for (auto& s : std::vector(strategies_.start)) co_await s->handle_user_turn_started();
  for (auto& s : std::vector(strategies_.stop)) co_await s->handle_user_turn_started();
  if (listener_) co_await listener_->on_user_turn_started(strategy, params);
}

bool UserTurnController::has_stop_decision(BaseUserTurnStopStrategy* s) const {
  return std::ranges::any_of(stop_decisions_, [&](auto& d) { return d.first == s; });
}

bool UserTurnController::stop_decided() const {
  if (strategies_.stop_mode == StrategyMode::All) return stop_decisions_.size() == strategies_.stop.size();
  bool any_waiting = false;
  for (auto& s : strategies_.stop) {
    if (!s->waits_for_inference()) continue;
    any_waiting = true;
    if (has_stop_decision(s.get())) return true;
  }
  return !any_waiting && !stop_decisions_.empty();
}

bool UserTurnController::ready_for_inference() const {
  return std::ranges::all_of(strategies_.stop,
                             [&](auto& s) { return s->waits_for_inference() || has_stop_decision(s.get()); });
}

UserTurnStoppedParams UserTurnController::stop_params() const {
  UserTurnStoppedParams p;
  // One decision saying the turn end was announced elsewhere, or that it confirms a
  // speculation, applies to the whole turn.
  for (auto& [_, d] : stop_decisions_) {
    p.enable_user_speaking_frames = p.enable_user_speaking_frames && d.enable_user_speaking_frames;
    p.confirms_speculation = p.confirms_speculation || d.confirms_speculation;
  }
  return p;
}

Awaitable<void> UserTurnController::on_user_turn_stopped(BaseUserTurnStopStrategy* strategy,
                                                         UserTurnStoppedParams params) {
  if (!user_turn_) co_return;
  if (auto it = std::ranges::find_if(stop_decisions_, [&](auto& d) { return d.first == strategy; });
      it != stop_decisions_.end()) {
    it->second = params;
  } else {
    stop_decisions_.emplace_back(strategy, params);
  }
  if (strategies_.stop_mode == StrategyMode::First) {
    if (!strategy->waits_for_inference() && !inference_triggered()) co_await trigger_inference(strategy);
  } else {
    // A speculation already withdrawn leaves nothing to confirm: handled like the
    // withdrawal, so the committed turn gets its own inference.
    if (params.confirms_speculation && inference_ != Inference::Speculative)
      co_await handle_user_turn_response_cancel();
    if (!inference_triggered() && ready_for_inference()) co_await trigger_inference(strategy);
  }
  if (stop_decided()) co_await trigger_user_turn_stop(strategy, stop_params());
}

Awaitable<void> UserTurnController::trigger_inference(BaseUserTurnStopStrategy* strategy,
                                                      std::optional<UserTurnSpeculation> speculation) {
  if (!user_turn_) co_return;
  inference_ = speculation ? Inference::Speculative : Inference::Triggered;
  stop_timeout_event_.set();
  if (listener_) co_await listener_->on_user_turn_inference_triggered(strategy, std::move(speculation));
}

Awaitable<void> UserTurnController::on_user_turn_speculation_started(BaseUserTurnStopStrategy* strategy,
                                                                     UserTurnSpeculation speculation) {
  co_await trigger_inference(strategy, std::move(speculation));
}

Awaitable<void> UserTurnController::on_user_turn_speculation_cancelled(BaseUserTurnStopStrategy*) {
  if (listener_) co_await listener_->on_user_turn_speculation_cancelled();
  // Every strategy learns the speculation is gone, as when its service withdraws it.
  co_await process_frame(std::make_shared<UserTurnResponseCancelFrame>());
}

Awaitable<void> UserTurnController::handle_user_turn_response_cancel() {
  // Decisions from strategies that wait for the inference were made on the cancelled
  // answer, so they no longer hold. The other decisions still say the user is done
  // (including one that confirmed the answer), so once they are all in, the turn's
  // answer runs again.
  inference_ = Inference::None;
  std::erase_if(stop_decisions_, [](auto& d) { return d.first->waits_for_inference(); });
  for (auto& d : stop_decisions_) d.second.confirms_speculation = false;
  if (!stop_decisions_.empty() && ready_for_inference()) co_await trigger_inference(stop_decisions_.front().first);
}

Awaitable<void> UserTurnController::end_user_turn_if_decided() {
  if (!stop_decisions_.empty() && stop_decided())
    co_await trigger_user_turn_stop(stop_decisions_.back().first, stop_params());
}

Awaitable<void> UserTurnController::trigger_user_turn_stop(BaseUserTurnStopStrategy* strategy,
                                                           UserTurnStoppedParams params) {
  if (!user_turn_ || user_speaking_) co_return;
  user_turn_ = false;
  stop_decisions_.clear();
  inference_ = Inference::None;
  stop_timeout_event_.set();
  for (auto& s : std::vector(strategies_.start)) co_await s->handle_user_turn_stopped();
  for (auto& s : std::vector(strategies_.stop)) co_await s->handle_user_turn_stopped();
  if (listener_) co_await listener_->on_user_turn_stopped(strategy, params);
}

Awaitable<void> UserTurnController::stop_timeout_handler() {
  while (true) {
    bool timed_out = false;
    try {
      co_await wait_for(stop_timeout_event_.wait(), Seconds(user_turn_stop_timeout_));
      stop_timeout_event_.clear();
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    if (!timed_out) continue;
    bool scheduled = std::ranges::any_of(strategies_.stop, [](auto& s) { return s->decision_scheduled(); });
    if (user_turn_ && !user_speaking_ && !scheduled) {
      if (listener_) co_await listener_->on_user_turn_stop_timeout();
      co_await trigger_user_turn_stop(nullptr, stop_params());
    }
  }
}

}  // namespace pipecat
