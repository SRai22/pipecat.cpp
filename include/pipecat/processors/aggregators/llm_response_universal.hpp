// The user and assistant context aggregators.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/audio/vad/vad_analyzer.hpp"
#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/turns/user_turn_controller.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat {

struct UserTurnStoppedMessage {
  std::optional<std::string> content;
  std::string timestamp;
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

struct LLMUserAggregatorParams {
  UserTurnStrategies user_turn_strategies;
  /// Seconds without activity before an open user turn is ended anyway.
  double user_turn_stop_timeout = 5.0;
  /// Fires on_user_turn_idle after this many seconds waiting for the user (0 disables).
  double user_idle_timeout = 0;
  /// Runs VAD on the input audio when set.
  std::shared_ptr<VADAnalyzer> vad_analyzer;
  /// Forces a speech stop when no audio arrives for this long while speaking (0 disables).
  double audio_idle_timeout = 1.0;
};

/// Aggregates the user's transcriptions into user messages and runs the LLM
/// when the user's turn ends.
///
/// Turn detection is delegated to a UserTurnController; with a VAD analyzer
/// the aggregator also runs VAD on InputAudioRawFrames.
///
/// Events:
/// - on_user_turn_started(), on_user_turn_inference_triggered()
/// - on_user_turn_stopped(UserTurnStoppedMessage), on_user_turn_stop_timeout()
/// - on_user_turn_message_added(UserTurnMessageAddedMessage), on_user_turn_idle()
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
  Awaitable<void> on_user_turn_inference_triggered(BaseUserTurnStopStrategy* strategy) override;
  Awaitable<void> on_user_turn_stopped(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params) override;
  Awaitable<void> on_user_turn_resumed(UserTurnResumedParams params) override;
  Awaitable<void> on_user_turn_stop_timeout() override;
  Awaitable<void> on_reset_aggregation(BaseUserTurnStartStrategy* strategy) override;

 private:
  Awaitable<std::string> push_aggregation_impl(bool run_llm);
  Awaitable<void> maybe_emit_user_turn_stopped(bool on_session_end);
  Awaitable<void> queued_broadcast_frame(std::function<FramePtr()> make);
  Awaitable<void> handle_audio(const AudioRawFrame& audio);
  Awaitable<void> audio_idle_handler();
  Awaitable<void> user_idle_handler();
  Awaitable<void> start_controllers();
  Awaitable<void> stop_controllers();

  LLMUserAggregatorParams params_;
  std::unique_ptr<UserTurnController> controller_;
  std::string user_turn_start_timestamp_;
  std::optional<std::string> full_user_turn_aggregation_;

  // VAD
  VADState vad_state_ = VADState::Quiet;
  double last_audio_time_ = 0;
  double speech_activity_time_ = 0;
  Task audio_idle_task_;

  // User idle
  bool waiting_for_user_ = false;
  Event user_activity_event_;
  Task user_idle_task_;
};

/// Aggregates the assistant's response (LLM / TTS text) into assistant
/// messages, and records function calls and their results in the context.
///
/// Events:
/// - on_assistant_turn_started(), on_assistant_turn_stopped(AssistantTurnStoppedMessage)
class LLMAssistantAggregator : public LLMContextAggregator {
 public:
  explicit LLMAssistantAggregator(LLMContextPtr context);

  bool has_function_calls_in_progress() const { return !function_calls_in_progress_.empty(); }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  /// Writes the aggregated response to the context. Returns the text.
  Awaitable<std::string> push_aggregation();

 private:
  Awaitable<void> handle_function_call_in_progress(const FunctionCallInProgressFrame& frame);
  Awaitable<void> handle_function_call_result(const FunctionCallResultFrame& frame);
  Awaitable<void> handle_function_call_cancel(const FunctionCallCancelFrame& frame);
  Awaitable<void> maybe_push_context();
  Awaitable<void> handle_text(const TextFrame& frame);
  void update_function_call_result(const std::string& tool_call_id, const std::string& result);
  Awaitable<void> trigger_assistant_turn_started();
  Awaitable<void> trigger_assistant_turn_stopped(bool interrupted = false);

  std::string assistant_turn_start_timestamp_;
  // nullptr until FunctionCallInProgressFrame arrives for a started call.
  std::map<std::string, std::shared_ptr<FunctionCallInProgressFrame>> function_calls_in_progress_;
  bool user_speaking_ = false;
  bool bot_speaking_ = false;
  bool context_push_owed_ = false;
  bool push_context_on_bot_stopped_speaking_ = false;
  std::vector<Task> context_updated_tasks_;
};

/// A user and an assistant aggregator sharing one context.
class LLMContextAggregatorPair {
 public:
  explicit LLMContextAggregatorPair(LLMContextPtr context, LLMUserAggregatorParams user_params = {});

  std::shared_ptr<LLMUserAggregator> user() const { return user_; }
  std::shared_ptr<LLMAssistantAggregator> assistant() const { return assistant_; }

 private:
  std::shared_ptr<LLMUserAggregator> user_;
  std::shared_ptr<LLMAssistantAggregator> assistant_;
};

}  // namespace pipecat
