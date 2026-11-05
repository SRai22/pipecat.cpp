// Cartesia streaming TTS over WebSocket.
#pragma once

#include <memory>
#include <string>

#include "pipecat/services/tts_service.hpp"
#include "pipecat/services/websocket_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct CartesiaTTSOptions {
  std::string api_key;
  std::string voice_id;
  std::string model = "sonic-3.6";
  std::string language = "en";
  std::string url = "wss://api.cartesia.ai/tts/websocket";
  std::string cartesia_version = "2026-03-01";
  std::string encoding = "pcm_s16le";
  TTSServiceOptions tts;
};

/// Sends each sentence on one Cartesia context per response, and streams the
/// audio back into the matching audio context.
class CartesiaTTSService : public TTSService {
 public:
  explicit CartesiaTTSService(CartesiaTTSOptions options);
  ~CartesiaTTSService() override;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override;
  Awaitable<void> flush_audio(const std::string& context_id) override;
  Awaitable<void> on_audio_context_interrupted(const std::string& context_id) override;

 protected:
  Awaitable<boost::json::object> update_settings(boost::json::object delta) override;

 private:
  boost::json::object build_msg(const std::string& text, bool continue_transcript, const std::string& context_id) const;
  Awaitable<void> on_message(WebsocketMessage msg);

  CartesiaTTSOptions cartesia_;
  std::unique_ptr<WebsocketConnection> ws_;
};

}  // namespace pipecat
