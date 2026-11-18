// A voice bot a browser talks to over WebRTC (SmallWebRTC), served on http://localhost:7860.
//
//   example_smallwebrtc_voice_bot          Deepgram STT -> OpenAI LLM -> Cartesia TTS. Needs DEEPGRAM_API_KEY,
//                                          OPENAI_API_KEY, CARTESIA_API_KEY (and optionally CARTESIA_VOICE_ID).
//   example_smallwebrtc_voice_bot --echo   Sends your voice and your messages back. No API keys.
//
// Point a Pipecat web client (for instance the small-webrtc-prebuilt UI) at the server's /api/offer.
// Needs a build with -DPIPECAT_WITH_WEBRTC=ON.

#include <cstdlib>
#include <cstring>
#include <iostream>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/cartesia/tts.hpp"
#include "pipecat/services/deepgram/stt.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

/// Sends audio back, and each client message back as {"echo": message}.
class EchoProcessor : public FrameProcessor {
 public:
  EchoProcessor() : FrameProcessor({}, "EchoProcessor") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* a = frame_cast<InputAudioRawFrame>(frame)) {
      co_await push_frame(std::make_shared<OutputAudioRawFrame>(a->audio, a->sample_rate, a->num_channels));
    } else if (auto* m = frame_cast<InputTransportMessageFrame>(frame)) {
      if (direction == FrameDirection::Downstream) {
        co_await push_frame(std::make_shared<OutputTransportMessageFrame>(json::object{{"echo", m->message}}));
      }
    } else {
      co_await push_frame(frame, direction);
    }
  }
};

/// One client's session: its own transport, pipeline and runner, until the client leaves.
Awaitable<void> run_session(std::shared_ptr<SmallWebRTCConnection> connection, bool echo) {
  TransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  auto transport = std::make_shared<SmallWebRTCTransport>(connection, params);

  std::shared_ptr<LLMContext> context;
  std::vector<FrameProcessorPtr> processors;
  if (echo) {
    processors = {transport->input(), std::make_shared<EchoProcessor>(), transport->output()};
  } else {
    auto stt = std::make_shared<DeepgramSTTService>(DeepgramSTTOptions{.api_key = env("DEEPGRAM_API_KEY")});
    auto llm = std::make_shared<OpenAILLMService>(OpenAILLMOptions{
        .api_key = env("OPENAI_API_KEY"),
        .llm = {.system_instruction = "You are a helpful assistant in a voice conversation. Keep your answers short "
                                      "and don't use special characters, since they will be spoken."}});
    auto tts = std::make_shared<CartesiaTTSService>(CartesiaTTSOptions{
        .api_key = env("CARTESIA_API_KEY"), .voice_id = env("CARTESIA_VOICE_ID", "71a7ad14-091c-4e8e-a314-022ece01c121")});
    context = std::make_shared<LLMContext>();
    auto aggregators = std::make_shared<LLMContextAggregatorPair>(
        context, LLMUserAggregatorParams{.vad_analyzer = std::make_shared<SileroVADAnalyzer>()});
    processors = {transport->input(), stt, aggregators->user(), llm, tts, transport->output(), aggregators->assistant()};
  }

  auto worker = std::make_shared<PipelineWorker>(
      std::make_shared<Pipeline>(processors),
      PipelineWorkerOptions{.params = {.enable_metrics = true, .enable_usage_metrics = true}, .enable_rtvi = true});

  transport->add_event_handler("on_client_connected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client connected: {}", pc_id);
    if (context) {
      context->add_message({{"role", "user"}, {"content", "Say hello and briefly introduce yourself."}});
      co_await worker->queue_frame(std::make_shared<LLMRunFrame>());
    }
  });
  transport->add_event_handler("on_client_disconnected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client {} disconnected", pc_id);
    co_await worker->cancel("client disconnected");
  });

  WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
  co_await runner.add_worker(worker);
  co_await runner.run();
}

Awaitable<void> serve(bool echo) {
  auto ex = co_await asio::this_coro::executor;
  auto handler = std::make_shared<SmallWebRTCRequestHandler>(
      std::vector<IceServer>{{.url = "stun:stun.l.google.com:19302"}});
  SmallWebRTCHttpServer server(
      handler,
      [ex, echo](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
        // The session runs on its own while the answer goes back to the client.
        asio::co_spawn(ex, run_session(std::move(connection), echo), asio::detached);
        co_return;
      },
      "0.0.0.0", 7860);
  co_await server.run();
}

}  // namespace

int main(int argc, char** argv) {
  bool echo = argc > 1 && std::strcmp(argv[1], "--echo") == 0;
  try {
    run_main([echo] { return serve(echo); });
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
