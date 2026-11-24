// Turn completion by the LLM: the extension that reads the marker opening each response, and the
// stop strategy that decides on it.
#pragma once

#include <optional>
#include <string>

#include "pipecat/services/llm_extension.hpp"
#include "pipecat/turns/user_turn_completion.hpp"
#include "pipecat/turns/user_turn_strategies.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Reads the turn-completion marker that opens each of the model's responses.
///
/// Each response starts with a marker: complete (the turn is done), short (the user will continue
/// shortly) or long (the user needs more time). The extension strips the marker from the spoken text
/// and reports it:
///
/// - upstream, once per inference, as a `UserTurnCompletionFrame` for `LLMTurnCompletionUserTurnStopStrategy`.
///   A tool call before any marker reports a complete turn, and a response without a marker reports no kind;
/// - in both directions as a `UserTurnInferenceCompletedFrame` when the turn is complete;
/// - downstream as an `LLMMarkerFrame`, which the assistant aggregator writes to the context.
///
/// Text after a short or long marker is not spoken: the marker is the whole response. When the
/// response ends, its raw text and marker are reported downstream as an `LLMMarkerResponseFrame`.
///
/// Not for an application to attach: the strategy installs it and acts on its reports.
/// `filter_incomplete_user_turn_strategies()` is how an application turns turn completion on.
class LLMTurnCompletionExtension : public LLMExtension {
 public:
  explicit LLMTurnCompletionExtension(UserTurnCompletionConfig config = {});

  const UserTurnCompletionConfig& config() const { return config_; }
  std::optional<std::string> system_instruction() const override { return config_.completion_instructions(); }
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<std::vector<FramePtr>> filter_push_frame(FramePtr frame, FrameDirection direction) override;

 private:
  enum class Verdict { None, Complete, Incomplete };

  Awaitable<std::vector<FramePtr>> filter_text(FramePtr frame);
  Awaitable<FramePtr> mark(const std::string& marker, const std::string& kind);
  Awaitable<void> report_turn_completion(std::optional<std::string> kind, std::optional<std::string> marker);
  FramePtr response_report();
  std::vector<FramePtr> reset_turn();

  UserTurnCompletionConfig config_;
  /// The `LLMContextFrame` that started the current inference, and whether its judgment was reported.
  std::optional<uint64_t> context_frame_id_;
  bool turn_completion_reported_ = false;
  std::string turn_text_buffer_;
  std::string response_raw_;
  std::optional<std::pair<std::string, std::string>> response_marker_;  ///< marker, kind
  /// None until a marker is read, so text is buffered; Incomplete also latches, so text a model streams
  /// after the marker stays suppressed.
  Verdict verdict_ = Verdict::None;
};

/// Decides the user is done only when the LLM marks the turn complete.
///
/// Installs `LLMTurnCompletionExtension` on the LLM (every LLM behind a switcher, not only the active one).
/// The strategy waits for the turn's inference rather than listening to the user, so it needs other stop
/// strategies to decide the user stopped; once they have, the inference runs. It decides on that
/// inference's complete marker, on a tool call, or on a response with no marker. A short or long marker
/// leaves the turn open: if the user then stays quiet for the configured timeout, the strategy decides the
/// user is done and asks the LLM to re-engage them. Another inference answering the user in the meantime
/// cancels the re-prompt; the user speaking again waits for the next inference instead.
///
/// An eager end of turn answers the turn speculatively, and the strategy decides on that answer too: a
/// short or long marker withdraws it.
class LLMTurnCompletionUserTurnStopStrategy : public BaseUserTurnStopStrategy {
 public:
  explicit LLMTurnCompletionUserTurnStopStrategy(UserTurnCompletionConfig config = {});

  const UserTurnCompletionConfig& config() const { return config_; }
  bool waits_for_inference() const override { return true; }
  bool decision_scheduled() const override { return reprompt_task_ != nullptr; }
  Awaitable<void> cleanup() override;
  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> handle_user_turn_stopped() override;
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  Awaitable<void> configure_llm();
  Awaitable<void> handle_user_started_speaking();
  Awaitable<void> handle_report(const UserTurnCompletionFrame& report);
  Awaitable<void> start_reprompt(const std::string& kind);
  Awaitable<void> reprompt_handler(double timeout, std::string prompt);
  Awaitable<void> cancel_reprompt();

  UserTurnCompletionConfig config_;
  /// The inference whose marker this strategy decides on.
  std::optional<uint64_t> awaited_id_;
  bool awaited_speculation_ = false;
  Task reprompt_task_;
};

/// The stop strategies of `base` (the defaults when empty) plus the LLM turn-completion gate: the turn
/// ends once the LLM marks it complete. Works with either `stop_mode`.
UserTurnStrategies filter_incomplete_user_turn_strategies(UserTurnCompletionConfig config = {},
                                                          UserTurnStrategies base = {});

}  // namespace pipecat
