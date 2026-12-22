#include "pipecat/services/openai/tts.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pipecat/utils/network.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

/// Mono 16-bit PCM from a mono WAV holding 16-bit integer or 32-bit float samples, and its rate.
std::pair<std::string, int> decode_wav(std::string_view wav) {
  auto u16 = [&](size_t at) { uint16_t v; std::memcpy(&v, wav.data() + at, 2); return v; };
  auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, wav.data() + at, 4); return v; };
  uint16_t format = 0, channels = 0, bits = 0;
  uint32_t rate = 0;
  for (size_t at = 12; wav.size() >= 12 && wav.substr(8, 4) == "WAVE" && at + 8 <= wav.size();) {
    auto id = wav.substr(at, 4);
    size_t size = std::min<size_t>(u32(at + 4), wav.size() - at - 8);
    size_t body = at + 8;
    if (id == "fmt " && size >= 16) {
      format = u16(body);
      channels = u16(body + 2);
      rate = u32(body + 4);
      bits = u16(body + 14);
    } else if (id == "data") {
      if (channels != 1 || rate == 0) break;
      if (format == 1 && bits == 16) return {std::string(wav.substr(body, size & ~size_t{1})), static_cast<int>(rate)};
      if (format != 3 || bits != 32) break;
      std::string pcm(size / 4 * 2, '\0');
      for (size_t i = 0; i < size / 4; ++i) {
        float f;
        std::memcpy(&f, wav.data() + body + i * 4, 4);
        auto s = static_cast<int16_t>(std::isfinite(f) ? std::clamp(f, -1.0f, 1.0f) * 32767.0f : 0.0f);
        std::memcpy(pcm.data() + i * 2, &s, 2);
      }
      return {std::move(pcm), static_cast<int>(rate)};
    }
    at = body + size + (size & 1);
  }
  throw std::runtime_error("unsupported WAV audio (mono 16-bit or 32-bit float expected)");
}

}  // namespace

OpenAITTSService::OpenAITTSService(OpenAITTSOptions options)
    : TTSService(json::object{{"model", options.model}, {"voice", options.voice}}, options.tts, "OpenAITTSService"),
      openai_(std::move(options)) {}

Awaitable<void> OpenAITTSService::run_tts(const std::string& text, const std::string& context_id) {
  json::object body{{"input", text},
                    {"model", setting_string("model", openai_.model)},
                    {"voice", setting_string("voice", openai_.voice)},
                    {"response_format", "pcm"}};
  if (openai_.instructions) body["instructions"] = *openai_.instructions;
  if (openai_.speed) body["speed"] = *openai_.speed;

  // Chunks can split a 16-bit sample; carry the odd byte to the next chunk.
  std::string carry;
  // Some compatible servers (OpenVINO Model Server) answer with a WAV whatever the format asked for; it is
  // collected whole and converted at the end.
  std::string head;
  std::optional<bool> is_wav;
  Headers headers{{"Content-Type", "application/json"}};
  if (!openai_.api_key.empty()) headers.emplace_back("Authorization", "Bearer " + openai_.api_key);
  co_await HttpClient::stream(
      "POST", openai_.base_url + "/audio/speech", std::move(headers), json::serialize(body),
      [&](std::string_view data) -> Awaitable<void> {
        if (is_wav == false) {
          co_await on_audio_chunk(carry, data, context_id);
          co_return;
        }
        head.append(data);
        if (is_wav || head.size() < 4) co_return;
        is_wav = head.starts_with("RIFF");
        if (!*is_wav) co_await on_audio_chunk(carry, head, context_id);
      },
      Seconds(30), Seconds(openai_.stream_idle_timeout_secs));
  if (is_wav == true) {
    auto [pcm, rate] = decode_wav(head);
    if (!pcm.empty())
      co_await append_to_audio_context(context_id, std::make_shared<TTSAudioRawFrame>(std::move(pcm), rate, 1, context_id));
  }
}

Awaitable<void> OpenAITTSService::on_audio_chunk(std::string& carry, std::string_view data, const std::string& context_id) {
  carry.append(data);
  size_t even = carry.size() & ~size_t{1};
  if (even == 0) co_return;
  auto frame = std::make_shared<TTSAudioRawFrame>(carry.substr(0, even), OPENAI_TTS_SAMPLE_RATE, 1, context_id);
  carry.erase(0, even);
  co_await append_to_audio_context(context_id, frame);
}

}  // namespace pipecat
