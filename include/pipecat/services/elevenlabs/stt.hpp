// ElevenLabs realtime speech-to-text over WebSocket.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "pipecat/services/segmented_stt_service.hpp"
#include "pipecat/services/stt_service.hpp"
#include "pipecat/services/websocket_service.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr double ELEVENLABS_REALTIME_TTFS_P99 = 0.3;
/// Seconds from the end of speech to the final transcript, 99th percentile, for the HTTP service.
inline constexpr double ELEVENLABS_TTFS_P99 = 2.01;

struct ElevenLabsSTTOptions {
  std::string api_key;
  std::string base_url = "https://api.elevenlabs.io";
  std::string model = "scribe_v2";
  /// ISO code sent as `language_code`; empty (the default) sends none and lets ElevenLabs detect the
  /// language. Python's service defaults to English instead.
  std::string language;
  /// Sent as `tag_audio_events` when set.
  std::optional<bool> tag_audio_events;
  /// Sent as repeated `keyterms` fields.
  std::vector<std::string> keyterms;
  /// Extra form fields and query parameters of `POST /v1/speech-to-text` (for example
  /// `enable_logging=true` as a query parameter, `diarize=false` as a form field).
  std::vector<std::pair<std::string, std::string>> extra_form_fields;
  std::vector<std::pair<std::string, std::string>> extra_query_params;
  /// Total time allowed for one upload and its response.
  double request_timeout_secs = 10.0;
  STTServiceOptions stt{.ttfs_p99_latency = ELEVENLABS_TTFS_P99};
};

/// ElevenLabs file-based speech to text: each VAD-delimited segment is uploaded as a WAV to
/// `POST {base_url}/v1/speech-to-text` (multipart form) and the response becomes one
/// `TranscriptionFrame`, whose `language` is the response's `language_code` ("eng" when missing)
/// and whose `result` is the whole response body. Empty text pushes nothing.
///
/// Needs a `VADProcessor` ahead of it. The request is awaited inside the service's input task, so
/// `request_timeout_secs` bounds how long interruptions wait behind it.
///
/// Settings (JSON, changeable at runtime with `STTUpdateSettingsFrame`, read for every request):
/// `model`, `language`, `tag_audio_events`, `keyterms` (array of strings). Values of the wrong type
/// are ignored rather than rejected: a `language` that is not a non-empty string sends no
/// `language_code`, a `tag_audio_events` that is not a bool is not sent, non-string `keyterms` are
/// skipped, and a non-string `model` falls back to the constructor's model.
class ElevenLabsSTTService : public SegmentedSTTService {
 public:
  explicit ElevenLabsSTTService(ElevenLabsSTTOptions options);

  /// `{base_url}/v1/speech-to-text` plus the extra query parameters.
  std::string build_url() const;
  /// The form for one upload of `wav`, from the current settings.
  MultipartForm build_form(const std::string& wav) const;

  Awaitable<void> run_segment(std::string audio) override;

 protected:
  /// Uploads the WAV and returns the response body. Throws on a non-2xx response or a timeout.
  /// Override to wrap the exchange (record the audio, attach data to the response).
  virtual Awaitable<boost::json::object> transcribe(std::string wav);

 private:
  ElevenLabsSTTOptions eleven_;
};

struct ElevenLabsRealtimeSTTOptions {
  std::string api_key;
  std::string base_url = "api.elevenlabs.io";
  std::string model = "scribe_v2_realtime";
  /// ISO-639-1/3 code; empty detects the language.
  std::string language;
  /// "manual" (Pipecat's VAD commits each segment) or "vad" (ElevenLabs decides).
  std::string commit_strategy = "manual";
  bool include_timestamps = false;
  bool include_language_detection = false;
  /// Extra query parameters (keyterms, vad_threshold, ...).
  std::vector<std::pair<std::string, std::string>> extra_params;
  STTServiceOptions stt{.ttfs_p99_latency = ELEVENLABS_REALTIME_TTFS_P99};
};

/// Streams audio to `/v1/speech-to-text/realtime`. In the manual commit
/// strategy the end of speech (VAD) commits the segment, and the committed
/// transcript is the finalized one. Idle connections get silent audio as a
/// keepalive.
class ElevenLabsRealtimeSTTService : public STTService {
 public:
  explicit ElevenLabsRealtimeSTTService(ElevenLabsRealtimeSTTOptions options);
  ~ElevenLabsRealtimeSTTService() override;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> run_stt(const std::string& audio) override;

  std::string build_url() const;

 protected:
  Awaitable<void> on_user_stopped_speaking() override;
  Awaitable<boost::json::object> update_settings(boost::json::object delta) override;

 private:
  Awaitable<void> on_message(WebsocketMessage msg);
  Awaitable<void> send_audio(const std::string& audio, bool commit);
  Awaitable<void> keepalive_handler();

  ElevenLabsRealtimeSTTOptions elevenlabs_;
  std::unique_ptr<WebsocketConnection> ws_;
  Task keepalive_task_;
  double last_send_time_ = 0;
};

}  // namespace pipecat
