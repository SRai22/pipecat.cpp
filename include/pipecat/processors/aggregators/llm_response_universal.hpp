// The user and assistant context aggregators.
#pragma once

#include <set>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/audio/vad/vad_analyzer.hpp"
#include "pipecat/turns/user_idle_controller.hpp"
#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/processors/aggregators/llm_context_summarizer.hpp"
#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/turns/user_mute.hpp"
#include "pipecat/turns/user_turn_controller.hpp"
#include "pipecat/utils/string.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct UserTurnStoppedMessage {
  std::optional<std::string> content;
  std::string timestamp;
  /// The turn's final readings of how the user spoke, merged, with `expressive` on and a perception
  /// producer in the pipeline.
  std::optional<std::vector<PerceptionSignal>> perception;
};

struct UserTurnMessageAddedMessage {
  std::string content;
  std::string timestamp;
};

struct AssistantTurnStoppedMessage {
  std::string content;
  bool interrupted = false;
  std::string timestamp;
};

/// A short acknowledgment the user said while the bot talks, such as "mhm"; it stays out of the LLM context.
struct UserBackchannelMessage {
  std::string content;
  std::string timestamp;
  std::string user_id;
};

/// A short acknowledgment the assistant said while the user talks, such as "Mm-hmm.".
struct AssistantBackchannelMessage {
  std::string content;
  std::string timestamp;
};

/// Shared plumbing of the user and assistant aggregators: both write into one
/// LLMContext.
class LLMContextAggregator : public FrameProcessor {
 public:
  LLMContextAggregator(LLMContextPtr context, std::string role, const char* type_name);

  const LLMContextPtr& context() const { return context_; }
  const boost::json::array& messages() const { return context_->messages(); }
  const std::string& role() const { return role_; }

  Awaitable<std::shared_ptr<LLMContextFrame>> push_context_frame(FrameDirection direction = FrameDirection::Downstream);
  void add_messages(const boost::json::array& messages) { context_->add_messages(messages); }
  void set_messages(boost::json::array messages) { context_->set_messages(std::move(messages)); }
  void set_tools(std::shared_ptr<ToolsSchema> tools) { context_->set_tools(std::move(tools)); }
  void set_tool_choice(boost::json::value choice) { context_->set_tool_choice(std::move(choice)); }

  virtual Awaitable<void> reset();
  std::string aggregation_string() const { return concatenate_aggregated_text(aggregation_); }

 protected:
  LLMContextPtr context_;
  std::string role_;
  std::vector<TextPartForConcatenation> aggregation_;
};

inline constexpr const char* DEFAULT_EMPTY_USER_TURN_INTERRUPTED_PROMPT =
    "The user may have said something while you were responding, but it was not "
    "recognized. Your response was cut off there, and the conversation only includes "
    "the part they heard, which may be none of it. Briefly ask them to repeat what they said, and "
    "repeat any question of yours they may have missed.";

/// How the user aggregator responds to a user turn with no transcript.
///
/// A turn can start on voice activity alone and end with no transcript (a cough,
/// background noise, speech the STT could not recognize). By default nothing is
/// written to the context and the LLM doesn't run. With this config the aggregator
/// can append a developer message for such a turn and run the LLM once.
///
/// - Interrupted: the turn started while the bot was thinking, speaking or running a
///   function call and cut it off; unanswered, the bot stays silent mid-response, so by
///   default the LLM runs and the bot asks the user to repeat. A turn before the bot
///   has first finished speaking counts as interrupted.
/// - Idle: the bot had finished and was waiting; answering what may be noise would be
///   intrusive, so by default the turn gets no answer.
struct EmptyUserTurnConfig {
  /// Developer message for an empty turn that interrupted the bot; unset leaves it unanswered.
  std::optional<std::string> interrupted_prompt = DEFAULT_EMPTY_USER_TURN_INTERRUPTED_PROMPT;
  /// Developer message for an empty turn while the bot was idle; unset (default) leaves it unanswered.
  std::optional<std::string> idle_prompt;
  /// How many empty turns in a row are answered; further ones wait for transcribed speech.
  int max_consecutive_recoveries = 1;
};

struct LLMUserAggregatorParams {
  UserTurnStrategies user_turn_strategies;
  /// How a turn that ends with no transcript is answered; unset disables recovery.
  std::optional<EmptyUserTurnConfig> empty_user_turn = EmptyUserTurnConfig{};
  /// While any says so, the user's frames (speech, audio, transcripts, interruptions) are dropped.
  std::vector<std::shared_ptr<BaseUserMuteStrategy>> user_mute_strategies;
  /// Seconds without activity before an open user turn is ended anyway.
  double user_turn_stop_timeout = 5.0;
  /// Fires on_user_turn_idle after this many seconds waiting for the user (0 disables).
  double user_idle_timeout = 0;
  /// Fires on_user_waiting after this many seconds of quiet while background work is in progress (0 disables).
  double user_waiting_timeout = 0;
  /// Runs VAD on the input audio when set.
  std::shared_ptr<VADAnalyzer> vad_analyzer;
  /// Forces a speech stop when no audio arrives for this long while speaking (0 disables).
  double audio_idle_timeout = 1.0;
  /// Expressive conversation: the readings of how the user spoke, from the transcriptions' `perception`,
  /// are written at the head of the user's message to the LLM.
  bool expressive = false;
};

/// Aggregates the user's transcriptions into user messages and runs the LLM
/// when the user's turn ends.
///
/// Turn detection is delegated to a UserTurnController; with a VAD analyzer
/// the aggregator also runs VAD on InputAudioRawFrames.
///
/// Events:
/// - on_user_turn_started(), on_user_turn_inference_triggered() (also for a speculative inference)
/// - on_user_turn_stopped(UserTurnStoppedMessage), on_user_turn_stop_timeout()
/// - on_user_turn_message_added(UserTurnMessageAddedMessage), on_user_turn_idle(), on_user_waiting()
/// - on_user_backchannel(UserBackchannelMessage)
/// - on_user_mute_started(), on_user_mute_stopped()
class LLMUserAggregator : public LLMContextAggregator, public UserTurnControllerListener {
 public:
  LLMUserAggregator(LLMContextPtr context, LLMUserAggregatorParams params = {});
  ~LLMUserAggregator() override;

  UserTurnController& user_turn_controller() { return *controller_; }

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> reset() override;
  /// Writes the aggregated text to the context and runs the LLM. Returns the text.
  Awaitable<std::string> push_aggregation();

  // UserTurnControllerListener
  Awaitable<void> on_controller_push_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> on_controller_broadcast_frame(std::function<FramePtr()> make) override;
  Awaitable<void> on_user_turn_started(BaseUserTurnStartStrategy* strategy, UserTurnStartedParams params) override;
  Awaitable<void> on_user_turn_inference_triggered(BaseUserTurnStopStrategy* strategy,
                                                   std::optional<UserTurnSpeculation> speculation) override;
  Awaitable<void> on_user_turn_speculation_cancelled() override;
  Awaitable<void> on_user_turn_stopped(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params) override;
  Awaitable<void> on_user_turn_resumed(UserTurnResumedParams params) override;
  Awaitable<void> on_user_turn_stop_timeout() override;
  Awaitable<void> on_reset_aggregation(BaseUserTurnStartStrategy* strategy) override;

 private:
  Awaitable<std::string> push_aggregation_impl(bool run_llm);
  Awaitable<void> maybe_emit_user_turn_stopped(bool on_session_end, bool run_llm = true);
  Awaitable<void> run_speculative_inference(const UserTurnSpeculation& speculation);
  Awaitable<void> queued_broadcast_frame(std::function<FramePtr()> make);
  Awaitable<bool> maybe_mute_frame(const FramePtr& frame);
  Awaitable<void> trigger_llm_run();
  /// Runs the LLM for a user turn with no transcript (or whose answer was voided and the user
  /// said nothing new). Returns whether the LLM was asked to respond.
  Awaitable<bool> maybe_recover_empty_user_turn(bool interrupted_bot, bool turn_inference = false);
  Awaitable<void> handle_audio(const AudioRawFrame& audio);
  Awaitable<void> audio_idle_handler();
  Awaitable<void> start_controllers();
  Awaitable<void> stop_controllers();

  LLMUserAggregatorParams params_;
  std::unique_ptr<UserTurnController> controller_;
  std::string user_turn_start_timestamp_;
  /// The readings of how the user spoke: since the last message written to the context, and over the whole turn.
  std::optional<std::vector<PerceptionSignal>> perception_;
  std::optional<std::vector<PerceptionSignal>> turn_perception_;
  std::optional<std::string> full_user_turn_aggregation_;
  bool user_is_muted_ = false;

  // Empty user turn recovery
  bool user_turn_interrupted_bot_ = false;
  bool user_turn_answer_voided_ = false;
  int consecutive_empty_recoveries_ = 0;

  // VAD
  VADState vad_state_ = VADState::Quiet;
  double last_audio_time_ = 0;
  double speech_activity_time_ = 0;
  Task audio_idle_task_;

  std::unique_ptr<UserIdleController> idle_controller_;
};

struct LLMAssistantAggregatorParams {
  /// Compress the context automatically when the configured thresholds are reached.
  /// Manual summarization (LLMSummarizeContextFrame) works either way.
  bool enable_auto_context_summarization = false;
  LLMAutoContextSummarizationConfig auto_context_summarization_config;
};

/// Aggregates the assistant's response (LLM / TTS text) into assistant
/// messages, and records function calls and their results in the context.
///
/// Owns an LLMContextSummarizer that watches the frames it sees; see there for how context
/// is summarized.
///
/// Events:
/// - on_assistant_turn_started(), on_assistant_turn_stopped(AssistantTurnStoppedMessage)
/// - on_assistant_backchannel(AssistantBackchannelMessage)
/// - on_summary_applied(SummaryAppliedEvent)
class LLMAssistantAggregator : public LLMContextAggregator {
 public:
  explicit LLMAssistantAggregator(LLMContextPtr context, LLMAssistantAggregatorParams params = {});

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;

  bool has_function_calls_in_progress() const { return !function_calls_in_progress_.empty(); }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  /// Writes the aggregated response to the context. Returns the text.
  Awaitable<std::string> push_aggregation();

 private:
  Awaitable<void> handle_function_call_in_progress(const FunctionCallInProgressFrame& frame);
  Awaitable<void> handle_function_call_result(const FunctionCallResultFrame& frame);
  Awaitable<void> handle_function_call_cancel(const FunctionCallCancelFrame& frame);
  Awaitable<void> maybe_push_context();
  Awaitable<void> handle_user_image_frame(std::shared_ptr<UserImageRawFrame> frame);
  Awaitable<void> handle_user_file_frame(const UserFileRawFrame& frame);
  /// Encodes the image into the context when it asks for that (`append_to_context`). Returns whether it did.
  Awaitable<bool> maybe_append_image_to_context(const UserImageRawFrame& frame);
  Awaitable<void> handle_text(const TextFrame& frame);
  Awaitable<void> handle_marker_frame(const LLMMarkerFrame& frame);
  /// Removes the turn-completion markers seen so far from an assistant transcript.
  std::string strip_turn_completion_markers(std::string text) const;
  void update_function_call_result(const std::string& tool_call_id, const std::string& result);
  /// Whether an async call's final result goes into a developer message because the conversation moved on:
  /// a user or developer message follows its "started" placeholder, or the placeholder is gone.
  bool is_deferred(const FunctionCallInProgressFrame& in_progress) const;
  Awaitable<void> trigger_assistant_turn_started();
  Awaitable<void> trigger_assistant_turn_stopped(bool interrupted = false);

  std::unique_ptr<LLMContextSummarizer> summarizer_;
  std::string assistant_turn_start_timestamp_;
  bool assistant_turn_interrupted_ = false;
  /// Markers seen on `LLMMarkerFrame`s: the only text stripped from the transcript.
  std::set<std::string> seen_turn_markers_;
  // nullptr until FunctionCallInProgressFrame arrives for a started call.
  std::map<std::string, std::shared_ptr<FunctionCallInProgressFrame>> function_calls_in_progress_;
  // Images that answered a function call's image request, held until its result arrives.
  std::map<std::string, std::shared_ptr<UserImageRawFrame>> function_calls_image_results_;
  bool user_speaking_ = false;
  bool bot_speaking_ = false;
  bool context_push_owed_ = false;
  bool push_context_on_bot_stopped_speaking_ = false;
  std::vector<Task> context_updated_tasks_;
};

/// A user and an assistant aggregator sharing one context.
class LLMContextAggregatorPair {
 public:
  explicit LLMContextAggregatorPair(LLMContextPtr context, LLMUserAggregatorParams user_params = {},
                                    LLMAssistantAggregatorParams assistant_params = {});

  std::shared_ptr<LLMUserAggregator> user() const { return user_; }
  std::shared_ptr<LLMAssistantAggregator> assistant() const { return assistant_; }

 private:
  std::shared_ptr<LLMUserAggregator> user_;
  std::shared_ptr<LLMAssistantAggregator> assistant_;
};

}  // namespace pipecat
