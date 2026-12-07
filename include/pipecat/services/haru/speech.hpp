// Haru-4B, a full-duplex speech-to-speech model, served by a websocket server
// (examples/haru_voice_bot/server/haru_server.py).
#pragma once

#include <memory>
#include <string>

#include <boost/json.hpp>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/services/ai_service.hpp"
#include "pipecat/services/websocket_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// The model's audio rate, in both directions.
inline constexpr int HARU_SAMPLE_RATE = 24000;

struct HaruSpeechOptions {
  std::string url = "ws://127.0.0.1:8770";
  /// Sent as the first message of every connection: persona, name, gender, backchannel, other_name,
  /// relationship, situation, lang, voice, speak_first, temperature, guidance, eop_bias, quantize. All optional.
  boost::json::object session;
  std::optional<std::string> name;
};

/// Speech in, speech out. Input audio goes to the sidecar; its audio comes back as TTSAudioRawFrames and its
/// transcript as TTSTextFrames. The model listens and talks at once and decides by itself when to speak, so
/// the pipeline needs no VAD, STT, LLM or aggregators, and interruptions are not acted on.
///
/// The transcript is grouped into sentences (a sentence end, or a pause in the text), the unit a UI shows as a
/// message.
///
/// Input audio is dropped until the sidecar reports its session ready (loading the voice and character card
/// takes about a second). A dropped connection starts a new session on reconnect.
///
/// Events: on_connected(), on_ready(), on_connection_error(std::string)
class HaruSpeechService : public AIService {
 public:
  explicit HaruSpeechService(HaruSpeechOptions options);
  ~HaruSpeechService() override;

  bool ready() const { return ready_; }

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  Awaitable<void> on_message(WebsocketMessage msg);
  /// Pushes the text collected so far as one sentence.
  Awaitable<void> flush_text();

  HaruSpeechOptions haru_;
  std::unique_ptr<WebsocketConnection> ws_;
  StreamResampler send_resampler_;
  bool ready_ = false;
  std::string pending_text_;
  double last_text_time_ = 0;
};

}  // namespace pipecat
