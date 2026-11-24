#include "pipecat/observers/speaking_observer.hpp"

#include <chrono>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

double system_seconds() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

const char* to_string(SpeechEventKind kind) {
  switch (kind) {
    case SpeechEventKind::UserSpeechStarted: return "user_speech_started";
    case SpeechEventKind::UserSpeechStopped: return "user_speech_stopped";
    case SpeechEventKind::UserTurnStarted: return "user_turn_started";
    case SpeechEventKind::UserTurnStopped: return "user_turn_stopped";
    case SpeechEventKind::BotSpeechStarted: return "bot_speech_started";
    case SpeechEventKind::BotSpeechStopped: return "bot_speech_stopped";
    case SpeechEventKind::Interruption: return "interruption";
  }
  return "";
}

SpeakingObserver::SpeakingObserver(std::function<double()> time_source)
    : BaseObserver(default_object_name("SpeakingObserver"), false),
      now_(time_source ? std::move(time_source) : system_seconds) {
  register_event_handler("on_speech_event");
}

Awaitable<void> SpeakingObserver::on_push_frame(const FramePushed& data) {
  // An interruption is broadcast, arriving as two frames each pushed for the first time once: read the
  // downstream one.
  if (data.frame->broadcast_sibling_id && data.direction != FrameDirection::Downstream) co_return;
  if (auto event = as_event(data.frame)) co_await call_event_handler("on_speech_event", std::move(*event));
}

std::optional<SpeechEvent> SpeakingObserver::as_event(const FramePtr& frame) {
  if (auto* f = frame_cast<VADUserStartedSpeakingFrame>(frame))
    // The detector's account of when speech began, which precedes its confirmation by the time it needed.
    return opens(SpeechEventKind::UserSpeechStarted, f->timestamp - f->start_secs);
  if (auto* f = frame_cast<VADUserStoppedSpeakingFrame>(frame))
    return closes(SpeechEventKind::UserSpeechStopped, SpeechEventKind::UserSpeechStarted, f->timestamp - f->stop_secs);
  if (is<UserStartedSpeakingFrame>(frame)) return opens(SpeechEventKind::UserTurnStarted, now_());
  if (is<UserStoppedSpeakingFrame>(frame))
    return closes(SpeechEventKind::UserTurnStopped, SpeechEventKind::UserTurnStarted, now_());
  if (is<BotStartedSpeakingFrame>(frame)) return opens(SpeechEventKind::BotSpeechStarted, now_());
  if (is<BotStoppedSpeakingFrame>(frame))
    return closes(SpeechEventKind::BotSpeechStopped, SpeechEventKind::BotSpeechStarted, now_());
  if (is<InterruptionFrame>(frame)) return SpeechEvent{SpeechEventKind::Interruption, now_(), std::nullopt};
  return std::nullopt;
}

SpeechEvent SpeakingObserver::opens(SpeechEventKind kind, double at) {
  open_[kind] = at;
  return {kind, at, std::nullopt};
}

// A stretch that began before the observer was watching closes without a start rather than borrowing one.
SpeechEvent SpeakingObserver::closes(SpeechEventKind kind, SpeechEventKind opened_by, double at) {
  std::optional<double> started;
  if (auto it = open_.find(opened_by); it != open_.end()) {
    started = it->second;
    open_.erase(it);
  }
  return {kind, at, started};
}

}  // namespace pipecat
