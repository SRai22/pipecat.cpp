// OpenAI text-to-speech over HTTP (streamed 24kHz PCM).
#pragma once

#include <optional>
#include <string>

#include "pipecat/services/tts_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr int OPENAI_TTS_SAMPLE_RATE = 24000;

struct OpenAITTSOptions {
  std::string api_key;
  std::string base_url = "https://api.openai.com/v1";
  /// How long a streamed reply may go silent before the call fails (and is retried when nothing has arrived).
  double stream_idle_timeout_secs = 120.0;
  std::string model = "gpt-4o-mini-tts";
  std::string voice = "alloy";
  std::optional<std::string> instructions;
  std::optional<double> speed;
  TTSServiceOptions tts;
};

/// Streams `{base_url}/audio/speech` as raw PCM into the audio context. A server that answers with a WAV
/// instead (mono, 16-bit or 32-bit float) is converted once the response is complete.
class OpenAITTSService : public TTSService {
 public:
  explicit OpenAITTSService(OpenAITTSOptions options);
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override;

 private:
  Awaitable<void> on_audio_chunk(std::string& carry, std::string_view data, const std::string& context_id);

  OpenAITTSOptions openai_;
};

}  // namespace pipecat
