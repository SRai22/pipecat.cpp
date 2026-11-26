#include "pipecat/services/openai/stt.hpp"

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

OpenAISTTService::OpenAISTTService(OpenAISTTOptions options)
    : SegmentedSTTService(json::object{{"model", options.model}, {"language", options.language}, {"prompt", options.prompt}},
                          options.stt, "OpenAISTTService"),
      openai_(std::move(options)) {}

Awaitable<void> OpenAISTTService::run_segment(std::string audio) {
  MultipartForm form;
  form.add_file("file", "audio.wav", "audio/wav", std::move(audio));
  form.add_field("model", setting_string("model", openai_.model));
  form.add_field("response_format", "json");
  auto language = setting_string("language");
  if (!language.empty()) form.add_field("language", language);
  if (auto prompt = setting_string("prompt"); !prompt.empty()) form.add_field("prompt", prompt);
  if (openai_.temperature) form.add_field("temperature", std::to_string(*openai_.temperature));
  Headers headers;
  if (!openai_.api_key.empty()) headers.emplace_back("Authorization", "Bearer " + openai_.api_key);

  co_await start_processing_metrics();
  auto response = co_await HttpClient::post_multipart(openai_.base_url + "/audio/transcriptions", std::move(headers),
                                                      std::move(form), Seconds(openai_.request_timeout_secs));
  boost::system::error_code ec;
  auto result = json::parse(response.body, ec);
  const json::value* text = !ec && result.is_object() ? result.as_object().if_contains("text") : nullptr;
  if (!text || !text->is_string()) throw std::runtime_error("transcription response has no text");
  std::string said(text->as_string());
  // Whisper models often answer with a leading space.
  auto first = said.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) co_return;
  said = said.substr(first, said.find_last_not_of(" \t\r\n") - first + 1);
  co_await stop_processing_metrics();
  logger::debug("{}: transcription [{}]", name(), said);
  co_await push_transcription(said, language.empty() ? std::nullopt : std::optional(language), result);
}

}  // namespace pipecat
