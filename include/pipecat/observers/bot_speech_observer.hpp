// Observer reporting the text the bot speaks.
#pragma once

#include <memory>

#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Reports the text the bot speaks, as the TTS service produces it. Each `TTSTextFrame` is reported once,
/// when the TTS service pushes it, which is ahead of its playback. A service that reports word timestamps
/// pushes one word per frame; one that doesn't pushes the pieces it produces, often a sentence. Expression
/// sounds and pauses are left out, since the bot doesn't say them as words.
///
/// After an interruption, the text of the cut-off reply that the TTS service still pushes is left out until it
/// starts its next reply, since the transport drops its audio. Uninterruptible text plays on, so it is still
/// reported.
///
/// Events (both synchronous, run in order on the observer's task, so handlers need to be fast):
/// - on_bot_text(std::shared_ptr<TTSTextFrame>): each frame the bot will speak.
/// - on_bot_speech_ended(bool interrupted): once after the text reported since it was last called, when the bot
///   stops speaking or is interrupted. Text reported before an interrupted end may not have been heard.
class BotSpeechObserver : public BaseObserver {
 public:
  BotSpeechObserver();

  Awaitable<void> on_push_frame(const FramePushed& data) override;

 private:
  Awaitable<void> end_speech(bool interrupted);

  bool speaking_ = false;      ///< Text was reported since speech last ended.
  bool bot_speaking_ = false;  ///< Between BotStartedSpeakingFrame and BotStoppedSpeakingFrame.
  /// From an interruption until the TTS service starts its next reply, the text it pushes belongs to the reply
  /// that was cut off.
  bool interrupted_ = false;
};

}  // namespace pipecat
