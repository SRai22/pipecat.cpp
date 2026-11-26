// OpenAI (and OpenAI-compatible) speech-to-text over HTTP.
#pragma once

#include <optional>
#include <string>

#include "pipecat/services/segmented_stt_service.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct OpenAISTTOptions {
  std::string api_key;
  /// Any server with `/audio/transcriptions` works (OpenVINO Model Server: `http://localhost:8000/v3`).
  std::string base_url = "https://api.openai.com/v1";
  std::string model = "gpt-4o-transcribe";
  /// ISO-639-1 code; empty lets the server detect the language.
  std::string language;
  std::string prompt;
  std::optional<double> temperature;
  /// Passed to the HTTP client. Raise it for a slow local model.
  double request_timeout_secs = 30.0;
  STTServiceOptions stt;
};

/// Uploads each VAD-delimited segment as a WAV to `POST {base_url}/audio/transcriptions` and pushes the
/// response's `text` as one `TranscriptionFrame`. Empty text pushes nothing.
///
/// Needs a `VADProcessor` ahead of it.
///
/// Settings (JSON, changeable with `STTUpdateSettingsFrame`): `model`, `language`, `prompt`.
class OpenAISTTService : public SegmentedSTTService {
 public:
  explicit OpenAISTTService(OpenAISTTOptions options);

  Awaitable<void> run_segment(std::string audio) override;

 private:
  OpenAISTTOptions openai_;
};

}  // namespace pipecat
