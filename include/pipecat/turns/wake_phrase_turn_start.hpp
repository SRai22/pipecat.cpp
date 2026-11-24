// A start strategy that requires a wake phrase before the bot listens.
#pragma once

#include <regex>
#include <string>
#include <vector>

#include "pipecat/turns/user_turn_strategies.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Starts a turn when it hears a wake phrase in a final transcription, and then, until the inactivity
/// timeout, whenever the user starts speaking or a final transcription arrives (which covers speech VAD
/// missed). With `single_activation` the wake phrase is required before every turn. Speech before the
/// wake phrase is dropped from the aggregation.
///
/// It starts turns on its own, so use it as the only start strategy, or as one condition of a
/// `StrategyMode::All` list. Matching ignores case and punctuation ("Hey, Pipecat!" matches "hey pipecat")
/// and any amount of whitespace between the words. Match boundaries are checked for ASCII words only;
/// phrases in other scripts match anywhere in the text.
///
/// Events: on_wake_phrase_detected(std::string phrase), on_wake_phrase_timeout().
class WakePhraseUserTurnStartStrategy : public BaseUserTurnStartStrategy {
 public:
  struct Options {
    /// Wake phrases; entries blank after stripping punctuation are ignored.
    std::vector<std::string> phrases;
    /// Inactivity before going back to idle. In timeout mode the timer resets on activity (user, bot
    /// speech). In single activation mode it is a keepalive window: the strategy stays awake this long
    /// after the wake phrase, so the current turn can complete.
    double timeout = 10.0;
    bool single_activation = false;
  };
  enum class State { Idle, Awake };

  explicit WakePhraseUserTurnStartStrategy(Options options);

  State state() const { return state_; }
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;
  /// In timeout mode a turn starting is the activity that keeps the strategy awake.
  Awaitable<void> handle_user_turn_started() override;
  Awaitable<void> process_frame(FramePtr frame) override;

  /// Letters, digits and whitespace of `text`, lower-cased (ASCII). Non-ASCII bytes count as letters.
  static std::string strip_punctuation(const std::string& text);

 private:
  Awaitable<void> process_idle(const FramePtr& frame);
  Awaitable<void> process_awake(const FramePtr& frame);
  Awaitable<bool> check_wake_phrase(const std::string& text);
  Awaitable<void> transition_to_awake(const std::string& phrase);
  Awaitable<void> transition_to_idle();
  Awaitable<void> timeout_task_handler();

  struct Pattern {
    std::string phrase;
    std::regex regex;
  };

  Options options_;
  std::vector<Pattern> patterns_;
  State state_ = State::Idle;
  std::string accumulated_text_;
  Event timeout_event_;
  Task timeout_task_;
};

}  // namespace pipecat
