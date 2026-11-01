// ElevenLabs streaming TTS over WebSocket (multi-stream input).
#pragma once

#include <memory>
#include <set>
#include <string>

#include "pipecat/services/tts_service.hpp"
#include "pipecat/services/websocket_service.hpp"

namespace pipecat {

struct ElevenLabsTTSOptions {
  std::string api_key;
  std::string voice_id;
  std::string model = "eleven_flash_v2_5";
  std::string url = "wss://api.elevenlabs.io";
  /// e.g. {"stability": 0.5, "similarity_boost": 0.8}
  boost::json::object voice_settings;
  bool auto_mode = true;
  TTSServiceOptions tts;
};

/// One ElevenLabs context per response; audio streams back into the matching
/// audio context, and `isFinal` completes it.
class ElevenLabsTTSService : public TTSService {
 public:
  explicit ElevenLabsTTSService(ElevenLabsTTSOptions options);
  ~ElevenLabsTTSService() override;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override;
  /// Audio tags on Eleven v3 and v4, otherwise none.
  std::shared_ptr<BaseExpressionAdapter> get_expression_adapter() override;
  Awaitable<void> flush_audio(const std::string& context_id) override;
  Awaitable<void> on_audio_context_interrupted(const std::string& context_id) override;

 protected:
  Awaitable<boost::json::object> update_settings(boost::json::object delta) override;

 private:
  std::string build_url() const;
  Awaitable<void> on_message(WebsocketMessage msg);
  Awaitable<void> keepalive_handler();

  ElevenLabsTTSOptions eleven_;
  std::unique_ptr<WebsocketConnection> ws_;
  std::set<std::string> context_init_sent_;
  Task keepalive_task_;
};

}  // namespace pipecat
