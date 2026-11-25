// A stop strategy that lets a classifier decide whether the user's turn is complete.
#pragma once

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/turns/user_turn_strategies.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A classifier that could not answer.
class ClassifierError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/// A verdict on a turn: `choice` is "complete", "short" (the user was cut off) or "long" (the user
/// needs time).
struct TurnClassification {
  std::string choice;
  double confidence = 1.0;
};

/// Judges whether the user's turn so far is conversationally complete. No classifier is bundled:
/// implement this over a model or a service. Throw `ClassifierError` when no verdict is possible.
class TurnCompletionClassifier {
 public:
  virtual ~TurnCompletionClassifier() = default;
  /// `assistant` is the bot's last message, when known: whether "that's interesting" is an answer or an
  /// acknowledgement depends on what was asked.
  virtual Awaitable<TurnClassification> classify(std::optional<std::string> assistant, std::string user) = 0;
};

/// Decides the user is done when a classifier says their turn is complete.
///
/// Each time the user pauses with new words transcribed, the strategy asks the classifier whether the turn
/// so far is conversationally complete: "complete" reports that the user is done; "short" and "long"
/// report after `short_timeout` / `long_timeout` seconds unless the user continues. It asks once the
/// pause's words are in: when the STT finalizes their transcript, or when the STT's p99 latency has
/// passed since the user stopped.
///
/// If the classifier fails or takes longer than `classification_timeout`, the strategy reports at once,
/// so a turn never waits on a classifier that cannot answer. A pause with no words transcribed is not
/// classified; the controller's stop timeout ends such a turn.
class ClassifierUserTurnStopStrategy : public BaseUserTurnStopStrategy {
 public:
  struct Options {
    /// The conversation, so the classifier also sees the assistant's last message.
    LLMContextPtr context;
    double short_timeout = 5.0;
    double long_timeout = 10.0;
    double classification_timeout = 1.0;
  };

  // Two constructors, not `Options options = {}`: GCC cannot default-construct a nested struct there.
  explicit ClassifierUserTurnStopStrategy(std::shared_ptr<TurnCompletionClassifier> classifier);
  ClassifierUserTurnStopStrategy(std::shared_ptr<TurnCompletionClassifier> classifier, Options options);

  bool decision_scheduled() const override { return wait_task_ != nullptr; }
  Awaitable<void> cleanup() override;
  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> handle_user_turn_stopped() override;
  Awaitable<void> process_frame(FramePtr frame) override;

 private:
  Awaitable<void> handle_speech_started();
  Awaitable<void> handle_speech_stopped(double stt_wait);
  Awaitable<void> handle_transcription(const TranscriptionFrame& frame);
  Awaitable<void> maybe_classify();
  Awaitable<void> classify(std::string text);
  Awaitable<void> wait(double seconds);
  Awaitable<void> wait_for_stt(double seconds);
  Awaitable<void> cancel_pending();
  Awaitable<void> cancel_stt_wait();
  std::optional<std::string> last_assistant_message() const;

  std::shared_ptr<TurnCompletionClassifier> classifier_;
  Options options_;
  bool turn_open_ = false;
  bool user_speaking_ = false;
  std::string text_;
  /// The turn text last given to the classifier, so a pause without new words does not ask again.
  std::optional<std::string> classified_text_;
  double stt_timeout_ = 0.0;
  bool transcript_finalized_ = false;
  Task classify_task_;
  Task wait_task_;
  Task stt_wait_task_;
};

/// The stop strategies of `base` (the defaults when empty) plus a `ClassifierUserTurnStopStrategy`: the
/// turn ends once all of them have decided. An alternative to `filter_incomplete_user_turn_strategies()`
/// for an LLM that does not follow the marker instructions well. For the classifier alone, build the
/// stop list yourself.
UserTurnStrategies classifier_user_turn_strategies(std::shared_ptr<TurnCompletionClassifier> classifier,
                                                   ClassifierUserTurnStopStrategy::Options options = {},
                                                   UserTurnStrategies base = {});

}  // namespace pipecat
