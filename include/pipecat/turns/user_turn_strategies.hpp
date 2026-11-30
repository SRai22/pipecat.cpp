// Strategies deciding when a user turn starts and stops.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/audio/turn/backchannel.hpp"
#include "pipecat/audio/turn/smart_turn.hpp"
#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/base_object.hpp"
#include "pipecat/utils/string.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct UserTurnStartedParams {
  bool enable_interruptions = true;
  bool enable_user_speaking_frames = true;
};

struct UserTurnStoppedParams {
  bool enable_user_speaking_frames = true;
  /// A response generated ahead of this turn end already answers it, so inference must not run again.
  bool confirms_speculation = false;
};

/// A speculative inference a stop strategy has in flight: the turn is not over
/// yet, so the inference runs on a provisional context and its response is held
/// until the turn is confirmed.
struct UserTurnSpeculation {
  std::string text;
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
  virtual Awaitable<void> on_user_turn_speculation_started(BaseUserTurnStopStrategy* strategy,
                                                           UserTurnSpeculation speculation) = 0;
  virtual Awaitable<void> on_user_turn_speculation_cancelled(BaseUserTurnStopStrategy* strategy) = 0;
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
  /// Reports that the user is done. The controller combines the stop strategies'
  /// decisions into the turn end and runs the turn's inference once they have decided.
  virtual Awaitable<void> report_user_turn_stopped(bool enable_user_speaking_frames = true,
                                                   bool confirms_speculation = false);
  /// Starts a speculative inference for a turn that may not have ended.
  Awaitable<void> start_user_turn_speculation(UserTurnSpeculation speculation);
  /// Withdraws the speculation this strategy has in flight.
  Awaitable<void> cancel_user_turn_speculation();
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

struct BackchannelParams {
  /// Probability of taking the floor at which the bot is interrupted.
  float floor_threshold = 0.7f;
  /// Probability at which speech counts as a backchannel, once the user stops or the backstop passes.
  float backchannel_threshold = 0.7f;
  /// Speech this long is judged without waiting for the user to stop.
  double backstop_secs = 1.2;
};

/// While the bot speaks, a model judges the user's audio: taking the floor starts the turn at once, a
/// backchannel is kept out of the turn and the context and reported as a UserBackchannelFrame (when its final
/// transcription arrives); the model keeps listening, so "yeah... no, wait" still takes the floor. Speech the
/// model is unsure of starts the turn at its final transcription. While
/// the bot is quiet, VAD and transcriptions start the turn as usual.
///
/// Use it alone: a VAD or transcription start strategy beside it interrupts on every backchannel. The input
/// audio must be echo cancelled, and speech VAD misses while the bot talks starts no turn.
class BackchannelUserTurnStartStrategy : public BaseUserTurnStartStrategy {
 public:
  explicit BackchannelUserTurnStartStrategy(std::shared_ptr<BaseBackchannelDetector> detector = nullptr,
                                            BackchannelParams params = {}, bool enable_interruptions = true);
  Awaitable<void> process_frame(FramePtr frame) override;
  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> handle_user_turn_stopped() override;

 private:
  /// The verdict on speech that began while the bot spoke.
  enum class Overlap { None, Pending, Unsure, Backchannel };

  Awaitable<void> handle_audio(const InputAudioRawFrame& frame);
  Awaitable<void> handle_transcription(FramePtr frame);
  /// Settles speech that did not take the floor.
  Awaitable<void> judge();
  void bot_started();
  void bot_stopped();

  std::shared_ptr<BaseBackchannelDetector> detector_;
  BackchannelParams params_;
  StreamResampler resampler_;
  std::vector<float> samples_;  ///< Audio not yet a whole chunk.
  Overlap overlap_ = Overlap::None;
  bool user_speaking_ = false;
  bool turn_active_ = false;
  FramePtr held_;  ///< A final transcription that arrived before the verdict.
  double speech_secs_ = 0;
  float backchannel_ = 0;  ///< The latest verdict on a frame with the user's voice in it,
  long voiced_at_ = 0;     ///< and when that was.
  bool bot_speaking_ = false;
  // The model's clock is the user's audio, so its times are counted in samples heard.
  long heard_ = 0;
  std::optional<long> bot_onset_, bot_resumed_, bot_stop_;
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
  Awaitable<void> handle_transcription_finalized();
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

/// Ends the turn when a turn analyzer (e.g. the Smart Turn model) judges it
/// complete, then waits for the final transcript: at once for a finalized
/// one, otherwise until the STT's p99 latency has passed since the user
/// stopped. With `wait_for_transcript` false the analyzer alone decides.
class TurnAnalyzerUserTurnStopStrategy : public BaseUserTurnStopStrategy {
 public:
  explicit TurnAnalyzerUserTurnStopStrategy(std::shared_ptr<BaseTurnAnalyzer> turn_analyzer,
                                            bool wait_for_transcript = true)
      : BaseUserTurnStopStrategy("TurnAnalyzerUserTurnStopStrategy"),
        analyzer_(std::move(turn_analyzer)),
        wait_for_transcript_(wait_for_transcript) {}

  bool wait_for_transcript() const { return wait_for_transcript_; }
  void set_wait_for_transcript(bool value) { wait_for_transcript_ = value; }
  bool decision_scheduled() const override { return timeout_task_ != nullptr; }

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> handle_user_turn_stopped() override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  Awaitable<void> discard_pending_end_of_turn();
  Awaitable<void> handle_input_audio(const InputAudioRawFrame& frame);
  Awaitable<void> handle_vad_stopped(const VADUserStoppedSpeakingFrame& frame);
  Awaitable<void> handle_transcription(const TranscriptionFrame& frame);
  Awaitable<void> push_prediction(MetricsDataPtr metrics);
  Awaitable<void> timeout_handler(double timeout);
  Awaitable<void> cancel_timeout();
  Awaitable<void> maybe_report_user_turn_stopped();

  std::shared_ptr<BaseTurnAnalyzer> analyzer_;
  bool wait_for_transcript_;
  double stt_timeout_ = 0;
  double stop_secs_ = 0;
  std::string text_;
  bool turn_complete_ = false;
  bool vad_user_speaking_ = false;
  bool vad_stopped_ = false;
  bool transcript_finalized_ = false;
  bool timeout_expired_ = false;
  Task timeout_task_;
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

 protected:
  /// Clears per-turn state; runs at both turn boundaries.
  virtual Awaitable<void> reset();

  std::string text_;

 private:
  Awaitable<void> maybe_report_user_turn_stopped();
  Awaitable<void> transcript_timer_handler();
  Awaitable<void> report();

  double timeout_;
  bool wait_for_transcript_;
  bool user_speaking_ = false;
  bool seen_interim_results_ = false;
  bool turn_announced_elsewhere_ = false;
  bool turn_open_ = false;
  bool decided_ = false;
  Task transcript_task_;
};

/// Whether a committed transcript still matches the eager one a speculative
/// response was generated from.
class EagerMatchPolicy {
 public:
  virtual ~EagerMatchPolicy() = default;
  /// True keeps the speculative response; false discards it and answers `final`.
  virtual bool matches(const std::string& eager, const std::string& final) const = 0;
};

/// Keeps the response only when the transcripts are identical.
class ExactMatch : public EagerMatchPolicy {
 public:
  bool matches(const std::string& eager, const std::string& final) const override { return eager == final; }
};

/// Keeps the response when the transcripts differ only in case, punctuation and
/// whitespace, which services commonly add when they commit a transcript.
/// Case folding covers ASCII letters only.
class NormalizedMatch : public EagerMatchPolicy {
 public:
  bool matches(const std::string& eager, const std::string& final) const override;
  static std::string normalize(const std::string& text);
};

/// Answers an eager end of turn while the turn is still open.
///
/// Some STT services predict the end of a turn before committing to it, and
/// withdraw the prediction if the user turns out to be mid-sentence. This
/// strategy starts a response on the prediction, so the gap before the committed
/// end of turn is spent generating. A wrong prediction is withdrawn (a
/// UserTurnResponseCancelFrame) when the user resumes, when the committed
/// transcript differs per `match_policy`, or when the turn never commits within
/// `speculation_timeout`. Nothing the speculation produces reaches the user or the
/// context until the turn is confirmed; the user message written is always the
/// committed transcript. Install it with `eager_user_turn_strategies()`.
class EagerUserTurnStopStrategy : public ExternalUserTurnStopStrategy {
 public:
  explicit EagerUserTurnStopStrategy(std::shared_ptr<EagerMatchPolicy> match_policy = nullptr,
                                     double speculation_timeout = 5.0)
      : match_policy_(match_policy ? std::move(match_policy) : std::make_shared<NormalizedMatch>()),
        speculation_timeout_(speculation_timeout) {}

  Awaitable<void> process_frame(FramePtr frame) override;
  Awaitable<void> cleanup() override;

 protected:
  Awaitable<void> report_user_turn_stopped(bool enable_user_speaking_frames = true,
                                           bool confirms_speculation = false) override;
  Awaitable<void> reset() override;

 private:
  Awaitable<void> speculate(const EagerTranscriptionFrame& frame);
  Awaitable<void> speculation_timeout_handler(uint64_t id);
  /// Takes the speculation in flight, stopping the clock on it.
  Awaitable<std::optional<UserTurnSpeculation>> take_speculation();

  std::shared_ptr<EagerMatchPolicy> match_policy_;
  double speculation_timeout_;
  std::optional<UserTurnSpeculation> speculation_;
  // Transcripts committed since the last eager end of turn, which its prediction is checked against.
  std::vector<TextPartForConcatenation> committed_parts_;
  uint64_t speculation_id_ = 0;
  Task speculation_timeout_task_;
  /// The speculation this turn end confirmed: other stop strategies may still be
  /// deciding, and a stop asked for again confirms it again.
  std::optional<UserTurnSpeculation> confirmed_;
};

/// How a list of strategies reaches a decision.
enum class StrategyMode {
  All,    ///< Every strategy must decide.
  First,  ///< The first decision wins.
};

/// How a bot's list of strategies combines with the one a service recommends.
enum class MergeMode {
  Extend,   ///< The bot's strategies are added to the service's (or the defaults when none recommends any).
  Replace,  ///< The bot's list is used on its own.
};

/// How the bot's strategies combine with a service's. Only the bot sets these; a service's
/// recommendation contributes its lists.
struct UserTurnStrategiesParams {
  MergeMode start_merge_mode = MergeMode::Replace;
  MergeMode stop_merge_mode = MergeMode::Replace;
  /// Whether the bot's strategies replace both of a service's lists.
  bool replaces_service_strategies() const {
    return start_merge_mode == MergeMode::Replace && stop_merge_mode == MergeMode::Replace;
  }
};

/// The start and stop strategies of a user aggregator.
///
/// Defaults: start = [VAD, Transcription], stop = [SpeechTimeout].
struct UserTurnStrategies {
  std::vector<std::shared_ptr<BaseUserTurnStartStrategy>> start;
  std::vector<std::shared_ptr<BaseUserTurnStopStrategy>> stop;
  StrategyMode start_mode = StrategyMode::First;
  StrategyMode stop_mode = StrategyMode::All;

  /// What extending a service's lists adds: the strategies given, without the defaults filled in for a
  /// list left out. Unset means the whole list. The factories that append a strategy set these.
  std::optional<std::vector<std::shared_ptr<BaseUserTurnStartStrategy>>> start_extension;
  std::optional<std::vector<std::shared_ptr<BaseUserTurnStopStrategy>>> stop_extension;

  /// Fills empty lists with the defaults.
  void apply_defaults();

  /// Combines these strategies with the ones a service recommends (none: the defaults stand in).
  /// Call it before `apply_defaults()`, or set the extensions, so what the bot gave is known.
  UserTurnStrategies merge_with(const std::optional<UserTurnStrategies>& recommended,
                                const UserTurnStrategiesParams& params) const;
};

/// The start strategies Pipecat uses by default: VAD, then transcription.
std::vector<std::shared_ptr<BaseUserTurnStartStrategy>> default_user_turn_start_strategies();

/// The stop strategies Pipecat 1.7.0 uses by default: one `TurnAnalyzerUserTurnStopStrategy` around
/// the Smart Turn v3 model. Needs the library built with PIPECAT_WITH_ONNXRUNTIME and the model file
/// present (`PIPECAT_SMART_TURN_MODEL`, else `smart-turn-v3.2-cpu.onnx` in the data directory): the model
/// is loaded when this is called, and the call throws if it cannot be. `UserTurnStrategies::apply_defaults()` still fills an empty stop list with
/// `SpeechTimeoutUserTurnStopStrategy`, so to get Pipecat's default write
/// `strategies.stop = default_user_turn_stop_strategies();`, optionally followed by another strategy such
/// as a silence timeout. Several stop strategies end the turn when ANY of them decides, as they did
/// in Pipecat 1.7.0, only with `strategies.stop_mode = StrategyMode::First`; the default
/// (`StrategyMode::All`) waits for every one of them.
std::vector<std::shared_ptr<BaseUserTurnStopStrategy>> default_user_turn_stop_strategies();

/// Turns driven by another component (a service with its own turn detection).
UserTurnStrategies external_user_turn_strategies(bool enable_interruptions = true);

/// Turns driven by a service that predicts the end of a turn before committing to it.
UserTurnStrategies eager_user_turn_strategies(std::shared_ptr<EagerMatchPolicy> match_policy = nullptr,
                                              double speculation_timeout = 5.0, bool enable_interruptions = true);

}  // namespace pipecat
