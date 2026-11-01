// Strategies deciding when a user turn starts and stops.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/base_object.hpp"

namespace pipecat {

struct UserTurnStartedParams {
  bool enable_interruptions = true;
  bool enable_user_speaking_frames = true;
};

struct UserTurnStoppedParams {
  bool enable_user_speaking_frames = true;
};

class BaseUserTurnStartStrategy;
class BaseUserTurnStopStrategy;

/// Receives strategy decisions (the UserTurnController).
class UserTurnStrategyListener {
 public:
  virtual ~UserTurnStrategyListener() = default;
  virtual Awaitable<void> on_strategy_push_frame(FramePtr frame, FrameDirection direction) = 0;
  virtual Awaitable<void> on_strategy_broadcast_frame(std::function<FramePtr()> make) = 0;
  virtual Awaitable<void> on_user_turn_started(BaseUserTurnStartStrategy* strategy, UserTurnStartedParams params) = 0;
  virtual Awaitable<void> on_reset_aggregation(BaseUserTurnStartStrategy* strategy) = 0;
  virtual Awaitable<void> on_user_turn_stopped(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params) = 0;
};

/// Common plumbing of start and stop strategies.
class BaseUserTurnStrategy : public BaseObject {
 public:
  using BaseObject::BaseObject;
  using BaseObject::setup;
  void set_listener(UserTurnStrategyListener* listener) { listener_ = listener; }

  virtual Awaitable<void> setup(const FrameProcessorSetup& setup);
  Awaitable<void> cleanup() override { co_await BaseObject::cleanup(); }
  /// Called when the controller starts or stops a user turn.
  virtual Awaitable<void> handle_user_turn_started() { co_return; }
  virtual Awaitable<void> handle_user_turn_stopped() { co_return; }
  /// Sees every frame the user aggregator receives.
  virtual Awaitable<void> process_frame(FramePtr frame) { co_return; }

 protected:
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream);
  Awaitable<void> broadcast_frame(std::function<FramePtr()> make);

  UserTurnStrategyListener* listener_ = nullptr;
};

/// Decides when the user starts a turn.
class BaseUserTurnStartStrategy : public BaseUserTurnStrategy {
 public:
  explicit BaseUserTurnStartStrategy(bool enable_interruptions = true, const char* type_name = "BaseUserTurnStartStrategy")
      : BaseUserTurnStrategy(default_object_name(type_name)), enable_interruptions_(enable_interruptions) {}

  /// Whether this strategy turns ProposedUserStartedSpeakingFrames into turns.
  virtual bool resolves_proposed_turn_start_frames() const { return false; }

 protected:
  Awaitable<void> report_user_turn_started(std::optional<bool> enable_interruptions = std::nullopt,
                                           std::optional<bool> enable_user_speaking_frames = std::nullopt);
  Awaitable<void> trigger_reset_aggregation();

  bool enable_interruptions_;
};

/// Decides when the user ends a turn.
class BaseUserTurnStopStrategy : public BaseUserTurnStrategy {
 public:
  explicit BaseUserTurnStopStrategy(const char* type_name = "BaseUserTurnStopStrategy")
      : BaseUserTurnStrategy(default_object_name(type_name)) {}

  virtual bool resolves_proposed_turn_stop_frames() const { return false; }
  /// Whether this strategy decides only after the turn's inference runs.
  virtual bool waits_for_inference() const { return false; }
  /// Whether a decision is pending on a timer this strategy runs.
  virtual bool decision_scheduled() const { return false; }

 protected:
  Awaitable<void> report_user_turn_stopped(bool enable_user_speaking_frames = true);
};

/// Starts the turn when VAD detects speech.
class VADUserTurnStartStrategy : public BaseUserTurnStartStrategy {
 public:
  explicit VADUserTurnStartStrategy(bool enable_interruptions = true)
      : BaseUserTurnStartStrategy(enable_interruptions, "VADUserTurnStartStrategy") {}
  Awaitable<void> process_frame(FramePtr frame) override;
};

/// Starts the turn when a transcription arrives (interim ones too, by default).
class TranscriptionUserTurnStartStrategy : public BaseUserTurnStartStrategy {
 public:
  explicit TranscriptionUserTurnStartStrategy(bool use_interim = true, bool enable_interruptions = true)
      : BaseUserTurnStartStrategy(enable_interruptions, "TranscriptionUserTurnStartStrategy"), use_interim_(use_interim) {}
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  bool use_interim_;
};

/// Starts the turn only once the user has said at least `min_words` words
/// while the bot speaks (so short backchannels don't interrupt), and at the
/// first transcription otherwise.
class MinWordsUserTurnStartStrategy : public BaseUserTurnStartStrategy {
 public:
  explicit MinWordsUserTurnStartStrategy(int min_words = 3, bool use_interim = true, bool enable_interruptions = true)
      : BaseUserTurnStartStrategy(enable_interruptions, "MinWordsUserTurnStartStrategy"),
        min_words_(min_words),
        use_interim_(use_interim) {}
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  int min_words_;
  bool use_interim_;
  bool bot_speaking_ = false;
};

/// Takes its cue from another processor: a ProposedUserStartedSpeakingFrame
/// opens a turn (this strategy announces it), a UserStartedSpeakingFrame
/// adopts a turn already announced elsewhere.
class ExternalUserTurnStartStrategy : public BaseUserTurnStartStrategy {
 public:
  explicit ExternalUserTurnStartStrategy(bool enable_interruptions = true)
      : BaseUserTurnStartStrategy(enable_interruptions, "ExternalUserTurnStartStrategy") {}
  bool resolves_proposed_turn_start_frames() const override { return true; }
  Awaitable<void> process_frame(FramePtr frame) override;
};

/// Ends the turn once the user has been silent for `user_speech_timeout`
/// after VAD reports a stop, and the STT had time to deliver the final
/// transcript (its p99 latency, from STTMetadataFrame).
class SpeechTimeoutUserTurnStopStrategy : public BaseUserTurnStopStrategy {
 public:
  explicit SpeechTimeoutUserTurnStopStrategy(double user_speech_timeout = 0.6, bool wait_for_transcript = true)
      : BaseUserTurnStopStrategy("SpeechTimeoutUserTurnStopStrategy"),
        user_speech_timeout_(user_speech_timeout),
        wait_for_transcript_(wait_for_transcript) {}

  bool wait_for_transcript() const { return wait_for_transcript_; }
  void set_wait_for_transcript(bool value) { wait_for_transcript_ = value; }
  bool decision_scheduled() const override { return user_speech_timeout_task_ || stt_timeout_task_; }

  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> handle_user_turn_stopped() override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  Awaitable<void> reset(bool clear_vad_user_speaking);
  Awaitable<void> discard_pending_end_of_turn();
  Awaitable<void> restart_user_speech_timer();
  Awaitable<void> user_speech_timeout_handler(double timeout);
  Awaitable<void> stt_timeout_handler(double timeout);
  Awaitable<void> maybe_report_user_turn_stopped();
  Awaitable<void> cancel_all_tasks();

  double user_speech_timeout_;
  bool wait_for_transcript_;
  double stt_timeout_ = 0;
  double stop_secs_ = 0;
  std::string text_;
  bool vad_user_speaking_ = false;
  bool transcript_finalized_ = false;
  bool vad_stopped_ = false;
  bool user_speech_wait_done_ = false;
  bool stt_wait_done_ = false;
  Task user_speech_timeout_task_;
  Task stt_timeout_task_;
};

/// The end-of-turn counterpart of ExternalUserTurnStartStrategy. Holds the
/// turn open until transcripts settle for `timeout` seconds, unless
/// `wait_for_transcript` is false.
class ExternalUserTurnStopStrategy : public BaseUserTurnStopStrategy {
 public:
  explicit ExternalUserTurnStopStrategy(double timeout = 0.5, bool wait_for_transcript = true)
      : BaseUserTurnStopStrategy("ExternalUserTurnStopStrategy"), timeout_(timeout), wait_for_transcript_(wait_for_transcript) {}
  bool resolves_proposed_turn_stop_frames() const override { return true; }
  bool decision_scheduled() const override { return transcript_task_ != nullptr; }
  void set_wait_for_transcript(bool value) { wait_for_transcript_ = value; }

  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> handle_user_turn_stopped() override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  Awaitable<void> reset();
  Awaitable<void> maybe_report_user_turn_stopped();
  Awaitable<void> transcript_timer_handler();
  Awaitable<void> report();

  double timeout_;
  bool wait_for_transcript_;
  std::string text_;
  bool user_speaking_ = false;
  bool seen_interim_results_ = false;
  bool turn_announced_elsewhere_ = false;
  bool turn_open_ = false;
  bool decided_ = false;
  Task transcript_task_;
};

/// How a list of strategies reaches a decision.
enum class StrategyMode {
  All,    ///< Every strategy must decide.
  First,  ///< The first decision wins.
};

/// The start and stop strategies of a user aggregator.
///
/// Defaults: start = [VAD, Transcription], stop = [SpeechTimeout].
struct UserTurnStrategies {
  std::vector<std::shared_ptr<BaseUserTurnStartStrategy>> start;
  std::vector<std::shared_ptr<BaseUserTurnStopStrategy>> stop;
  StrategyMode start_mode = StrategyMode::First;
  StrategyMode stop_mode = StrategyMode::All;

  /// Fills empty lists with the defaults.
  void apply_defaults();
};

/// Turns driven by another component (a service with its own turn detection).
UserTurnStrategies external_user_turn_strategies(bool enable_interruptions = true);

}  // namespace pipecat
