// ElevenLabs realtime speech-to-text over WebSocket.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "pipecat/services/stt_service.hpp"
#include "pipecat/services/websocket_service.hpp"

namespace pipecat {

inline constexpr double ELEVENLABS_REALTIME_TTFS_P99 = 0.3;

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
