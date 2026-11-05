// Coordinates user turn strategies into turn start / stop decisions.
#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "pipecat/turns/user_turn_strategies.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct UserTurnResumedParams {
  bool enable_interruptions = true;
  bool inference_triggered = false;
};

/// What the controller reports (implemented by LLMUserAggregator).
class UserTurnControllerListener {
 public:
  virtual ~UserTurnControllerListener() = default;
  virtual Awaitable<void> on_controller_push_frame(FramePtr frame, FrameDirection direction) = 0;
  virtual Awaitable<void> on_controller_broadcast_frame(std::function<FramePtr()> make) = 0;
  virtual Awaitable<void> on_user_turn_started(BaseUserTurnStartStrategy* strategy, UserTurnStartedParams params) = 0;
  /// `speculation` is set when the inference runs for a turn that hasn't ended yet.
  virtual Awaitable<void> on_user_turn_inference_triggered(BaseUserTurnStopStrategy* strategy,
                                                           std::optional<UserTurnSpeculation> speculation) = 0;
  virtual Awaitable<void> on_user_turn_speculation_cancelled() = 0;
  virtual Awaitable<void> on_user_turn_stopped(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params) = 0;
  virtual Awaitable<void> on_user_turn_resumed(UserTurnResumedParams params) = 0;
  virtual Awaitable<void> on_user_turn_stop_timeout() = 0;
  virtual Awaitable<void> on_reset_aggregation(BaseUserTurnStartStrategy* strategy) = 0;
};

/// Feeds frames to the start and stop strategies and turns their decisions
/// into a user turn: started on the first start decision (or all, in
/// StrategyMode::All); inference triggered once every stop strategy that
/// doesn't wait for inference has decided; stopped once the stop mode is
/// satisfied and the user isn't speaking. An open turn with no activity for
/// `user_turn_stop_timeout` seconds is stopped anyway.
class UserTurnController : public BaseObject, public UserTurnStrategyListener {
 public:
  UserTurnController(UserTurnStrategies strategies, double user_turn_stop_timeout = 5.0);

  using BaseObject::setup;
  void set_listener(UserTurnControllerListener* listener) { listener_ = listener; }
  const UserTurnStrategies& strategies() const { return strategies_; }
  bool user_turn() const { return user_turn_; }

  bool resolves_proposed_turn_start_frames() const;
  bool resolves_proposed_turn_stop_frames() const;

  Awaitable<void> setup(const FrameProcessorSetup& setup);
  Awaitable<void> start();
  Awaitable<void> stop();
  Awaitable<void> cleanup() override;
  /// Replaces the strategies (e.g. with ones a service recommends).
  Awaitable<void> update_strategies(UserTurnStrategies strategies);

  Awaitable<void> process_frame(FramePtr frame);

  // UserTurnStrategyListener
  Awaitable<void> on_strategy_push_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> on_strategy_broadcast_frame(std::function<FramePtr()> make) override;
  Awaitable<void> on_user_turn_started(BaseUserTurnStartStrategy* strategy, UserTurnStartedParams params) override;
  Awaitable<void> on_reset_aggregation(BaseUserTurnStartStrategy* strategy) override;
  Awaitable<void> on_user_turn_stopped(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params) override;
  Awaitable<void> on_user_turn_speculation_started(BaseUserTurnStopStrategy* strategy,
                                                   UserTurnSpeculation speculation) override;
  Awaitable<void> on_user_turn_speculation_cancelled(BaseUserTurnStopStrategy* strategy) override;

 private:
  Awaitable<void> setup_strategies();
  Awaitable<void> cleanup_strategies();
  Awaitable<void> handle_speech_started();
  Awaitable<void> trigger_user_turn_start(BaseUserTurnStartStrategy* strategy, UserTurnStartedParams params);
  Awaitable<void> trigger_inference(BaseUserTurnStopStrategy* strategy,
                                    std::optional<UserTurnSpeculation> speculation = std::nullopt);
  Awaitable<void> handle_user_turn_response_cancel();
  Awaitable<void> trigger_user_turn_stop(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params);
  Awaitable<void> end_user_turn_if_decided();
  bool stop_decided() const;
  bool ready_for_inference() const;
  bool has_stop_decision(BaseUserTurnStopStrategy* s) const;
  UserTurnStoppedParams stop_params() const;
  Awaitable<void> stop_timeout_handler();

  UserTurnStrategies strategies_;
  double user_turn_stop_timeout_;
  UserTurnControllerListener* listener_ = nullptr;
  std::optional<FrameProcessorSetup> setup_;

  bool user_turn_ = false;
  bool user_speaking_ = false;
  /// The turn's inference: none yet, run for a decided turn, or run speculatively for an open one.
  enum class Inference { None, Triggered, Speculative };
  Inference inference_ = Inference::None;
  bool inference_triggered() const { return inference_ != Inference::None; }
  bool enable_interruptions_ = true;
  std::vector<std::pair<BaseUserTurnStartStrategy*, UserTurnStartedParams>> start_decisions_;
  std::vector<std::pair<BaseUserTurnStopStrategy*, UserTurnStoppedParams>> stop_decisions_;
  Event stop_timeout_event_;
  Task stop_timeout_task_;
};

}  // namespace pipecat
