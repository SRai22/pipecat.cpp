// A voice bot a browser talks to over WebRTC, with every model served locally by OpenVINO Model Server:
// browser -> Whisper -> LLM -> Kokoro -> browser. The browser cancels the echo.
//
// Environment, all optional: OVMS_BASE_URL, LLM_BASE_URL (another server for the LLM alone), OVMS_STT_MODEL, OVMS_LLM_MODEL, OVMS_TTS_MODEL, OVMS_TTS_VOICE. README.md here starts the server and the web UI (web/).
// Needs a build with -DPIPECAT_WITH_WEBRTC=ON.

#include <cstdlib>
#include <iostream>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/audio/vad_processor.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/services/openai/stt.hpp"
#include "pipecat/services/openai/tts.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/workers/runner.hpp"

#include "../request_settings.hpp"

using namespace pipecat;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

/// One client's session: its own transport, pipeline and runner, until the client leaves.
Awaitable<void> run_session(std::shared_ptr<SmallWebRTCConnection> connection) {
  TransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  auto transport = std::make_shared<SmallWebRTCTransport>(connection, params);

  auto base_url = env("OVMS_BASE_URL", "http://localhost:8000/v3");
  // The segmented STT needs VAD frames from ahead of it.
  auto vad = std::make_shared<VADProcessor>(std::make_shared<SileroVADAnalyzer>());
  auto stt = std::make_shared<OpenAISTTService>(OpenAISTTOptions{
      .base_url = base_url, .model = env("OVMS_STT_MODEL", "OpenVINO/whisper-base-int8-ov"), .language = "en"});
  auto llm = std::make_shared<OpenAILLMService>(OpenAILLMOptions{
      .base_url = env("LLM_BASE_URL", base_url.c_str()),
      .model = env("OVMS_LLM_MODEL", "OpenVINO/Qwen2.5-1.5B-Instruct-int4-ov"),
      .llm = {.system_instruction = requested_system_prompt(
                  connection, "You are a helpful assistant in a voice conversation. Keep your answers short and don't "
                              "use special characters, since they will be spoken.")}});
  auto tts = std::make_shared<OpenAITTSService>(OpenAITTSOptions{
      .base_url = base_url,
      .model = env("OVMS_TTS_MODEL", "OpenVINO/Kokoro-82M-int8-ov"),
      .voice = env("OVMS_TTS_VOICE", "af_heart")});

  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair aggregators(context);

  auto worker = std::make_shared<PipelineWorker>(
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{
          transport->input(), vad, stt, aggregators.user(), llm, tts, transport->output(), aggregators.assistant()}),
      PipelineWorkerOptions{.params = {.enable_metrics = true, .enable_usage_metrics = true}, .enable_rtvi = true});

  accept_system_prompt_changes(worker);
  transport->add_event_handler("on_client_connected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client connected: {}", pc_id);
    context->add_message({{"role", "user"}, {"content", "Say hello and briefly introduce yourself."}});
    co_await worker->queue_frame(std::make_shared<LLMRunFrame>());
  });
  transport->add_event_handler("on_client_disconnected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client {} disconnected", pc_id);
    co_await worker->cancel("client disconnected");
  });

  WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
  co_await runner.add_worker(worker);
  co_await runner.run();
}

Awaitable<void> serve() {
  auto ex = co_await asio::this_coro::executor;
  // No STUN server: the browser is on this machine.
  auto handler = std::make_shared<SmallWebRTCRequestHandler>(std::vector<IceServer>{});
  SmallWebRTCHttpServer server(
      handler,
      [ex](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
        // The session runs on its own while the answer goes back to the client.
        asio::co_spawn(ex, run_session(std::move(connection)), asio::detached);
        co_return;
      },
      "127.0.0.1", 7860);  // localhost only: there is no authentication
  std::cout << "Waiting for a client on http://localhost:7860 (start the web UI, see README.md)" << std::endl;
  co_await server.run();
}

}  // namespace

int main() {
  try {
    run_main(serve);
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
