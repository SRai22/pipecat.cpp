// Deepgram streaming STT over WebSocket.
#pragma once

#include <memory>
#include <string>

#include "pipecat/services/stt_service.hpp"
#include "pipecat/services/websocket_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr double DEEPGRAM_TTFS_P99 = 0.35;

struct DeepgramSTTOptions {
  std::string api_key;
  std::string model = "nova-3-general";
  std::string language = "en";
  std::string url = "wss://api.deepgram.com/v1/listen";
  bool interim_results = true;
  bool smart_format = true;
  bool punctuate = true;
  /// Extra query parameters (keyterm, endpointing, ...).
  std::vector<std::pair<std::string, std::string>> extra_params;
  STTServiceOptions stt{.ttfs_p99_latency = DEEPGRAM_TTFS_P99};
};

/// Streams audio to Deepgram's live transcription endpoint. Sends Finalize
/// when VAD reports the end of speech, and KeepAlive while idle.
class DeepgramSTTService : public STTService {
 public:
  explicit DeepgramSTTService(DeepgramSTTOptions options);
  ~DeepgramSTTService() override;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> run_stt(const std::string& audio) override;

 protected:
  Awaitable<void> on_user_stopped_speaking() override;
  Awaitable<boost::json::object> update_settings(boost::json::object delta) override;

 private:
  std::string build_url() const;
  Awaitable<void> on_message(WebsocketMessage msg);
  Awaitable<void> keepalive_handler();

  DeepgramSTTOptions deepgram_;
  std::unique_ptr<WebsocketConnection> ws_;
  Task keepalive_task_;
  double last_send_time_ = 0;
};

}  // namespace pipecat
