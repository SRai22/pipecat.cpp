#include "pipecat/observers/bot_speech_observer.hpp"

#include <algorithm>
#include <cctype>

#include "pipecat/transports/base_output.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

bool has_text(const std::string& text) {
  return std::any_of(text.begin(), text.end(), [](unsigned char c) { return !std::isspace(c); });
}

// An expression sound or pause is written into the reply by the LLM and carries the pts of the word beside
// it, but it is not the bot's words.
bool is_speech(const TTSTextFrame& frame) {
  return frame.text_type != TextType::EXPRESSION_SOUND && frame.text_type != TextType::EXPRESSION_PAUSE;
}

}  // namespace

BotSpeechObserver::BotSpeechObserver() : BaseObserver(default_object_name("BotSpeechObserver"), true) {
  // Every push: text the transport releases tells whether it played any audio.
  register_event_handler("on_bot_text", true);
  register_event_handler("on_bot_speech_ended", true);
}

Awaitable<void> BotSpeechObserver::on_push_frame(const FramePushed& data) {
  if (data.direction != FrameDirection::Downstream) co_return;
  const auto& frame = data.frame;
  if (is<InterruptionFrame>(frame)) {
    if (data.first_push) {
      // Speech ends here rather than on a BotStoppedSpeakingFrame, which an interruption doesn't always
      // produce: the transport pushes none while uninterruptible audio is still playing, nor when the bot
      // hadn't started speaking yet.
      interrupted_ = true;
      co_await end_speech(true);
    }
  } else if (is<TTSStartedFrame>(frame)) {
    interrupted_ = false;
  } else if (auto* text = frame_cast<TTSTextFrame>(frame); text && has_text(text->text) && is_speech(*text)) {
    if (interrupted_ && text->interruptible) co_return;
    if (data.first_push) {
      speaking_ = true;
      co_await call_event_handler("on_bot_text", std::dynamic_pointer_cast<TTSTextFrame>(frame));
    } else if (!text->pts.value_or(0) && dynamic_cast<BaseOutputTransport*>(data.source) && !bot_speaking_) {
      // The transport released untimed text it played no audio for, as when the TTS service failed, so no
      // BotStoppedSpeakingFrame will end it.
      co_await end_speech(false);
    }
  } else if (is<BotStartedSpeakingFrame>(frame)) {
    bot_speaking_ = true;
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_speaking_ = false;
    co_await end_speech(false);
  }
}

Awaitable<void> BotSpeechObserver::end_speech(bool interrupted) {
  if (!speaking_) co_return;
  speaking_ = false;
  co_await call_event_handler("on_bot_speech_ended", interrupted);
}

}  // namespace pipecat
