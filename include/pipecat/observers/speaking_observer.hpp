// Observer reporting who was speaking, and when.
#pragma once

#include <functional>
#include <map>
#include <optional>

#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// What happened, to whom, and at which layer. `UserSpeech*` is the speech itself as the voice activity
/// detector heard it (a cough, a false start or a mid-sentence pause appear only here); `UserTurn*` is the turn
/// strategy's ruling on that speech, which follows it by however long the ruling took.
enum class SpeechEventKind {
  UserSpeechStarted,
  UserSpeechStopped,
  UserTurnStarted,
  UserTurnStopped,
  BotSpeechStarted,
  BotSpeechStopped,
  Interruption,
};

/// "user_speech_started", "user_speech_stopped", "user_turn_started", "user_turn_stopped",
/// "bot_speech_started", "bot_speech_stopped" or "interruption".
const char* to_string(SpeechEventKind kind);

/// One moment in the conversation's speaking lifecycle.
struct SpeechEvent {
  SpeechEventKind kind = SpeechEventKind::Interruption;
  /// Unix timestamp of the moment itself, in seconds. User speech is timed to when it began and ended, not to
  /// when the detector confirmed it.
  double timestamp = 0;
  /// When the matching stretch began, on the moments that end one.
  std::optional<double> started_at;
};

/// Reports every moment of the speaking lifecycle as it happens. The moments that close a stretch of speech
/// name where it began, so an interval reads whole from one record; what a turn is stays with the reader.
///
/// Events: on_speech_event(SpeechEvent)
class SpeakingObserver : public BaseObserver {
 public:
  /// `time_source` reads the current time in seconds; a test can supply one to place moments.
  explicit SpeakingObserver(std::function<double()> time_source = {});

  Awaitable<void> on_push_frame(const FramePushed& data) override;

 private:
  std::optional<SpeechEvent> as_event(const FramePtr& frame);
  SpeechEvent opens(SpeechEventKind kind, double at);
  SpeechEvent closes(SpeechEventKind kind, SpeechEventKind opened_by, double at);

  std::function<double()> now_;
  // When each open stretch began, so the moment that closes one can carry it.
  std::map<SpeechEventKind, double> open_;
};

}  // namespace pipecat
