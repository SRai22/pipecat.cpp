#include "pipecat/services/openai/tts.hpp"

#include "pipecat/utils/network.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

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
  Headers headers{{"Authorization", "Bearer " + openai_.api_key}, {"Content-Type", "application/json"}};
  co_await HttpClient::stream(
      "POST", openai_.base_url + "/audio/speech", std::move(headers), json::serialize(body),
      [this, &carry, &context_id](std::string_view data) { return on_audio_chunk(carry, data, context_id); });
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
