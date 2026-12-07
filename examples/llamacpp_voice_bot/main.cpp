// A voice bot a browser talks to over WebRTC, with whisper.cpp and llama.cpp running inside this process:
// browser -> whisper.cpp -> llama.cpp -> Kokoro -> browser. The browser cancels the echo.
// Speech is made by an OpenAI-compatible server; README.md here starts one.
//
// Environment: LLAMA_MODEL (a GGUF chat model) and WHISPER_MODEL (a ggml-*.bin file) are required; TTS_BASE_URL,
// TTS_MODEL and TTS_VOICE are optional. A backchannel ("mm-hmm") does not interrupt the bot; BACKCHANNEL=0 turns
// that off. LLAMA_GPU_LAYERS (e.g. 999 for all) and WHISPER_GPU=1 use the GPU backend of the build (Metal on macOS).
// Needs a build with -DPIPECAT_WITH_WEBRTC=ON -DPIPECAT_WITH_LLAMA=ON -DPIPECAT_WITH_WHISPER=ON.

#include <cstdlib>
#include <iostream>
#include <stdexcept>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/audio/vad_processor.hpp"
#include "pipecat/services/llamacpp/llm.hpp"
#include "pipecat/services/openai/tts.hpp"
#include "pipecat/services/whispercpp/stt.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

/// The system prompt a client asked for in its start request (`{"system_prompt": "..."}`), or `fallback`. It comes
/// from the client, so it must be a string of reasonable size.
std::string requested_system_prompt(const std::shared_ptr<SmallWebRTCConnection>& connection, const std::string& fallback) {
  const auto& data = connection->request_data();
  if (!data.is_object()) return fallback;
  auto* v = data.as_object().if_contains("system_prompt");
  if (!v || !v->is_string() || v->as_string().empty() || v->as_string().size() > 4000) return fallback;
  return std::string(v->as_string());
}

/// Loaded once, shared by all sessions.
struct Models {
  std::shared_ptr<LlamaCppModel> llm;
  std::shared_ptr<WhisperCppModel> stt;
};

/// One client's session: its own transport, pipeline and runner, until the client leaves.
Awaitable<void> run_session(std::shared_ptr<SmallWebRTCConnection> connection, Models models) {
  TransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  auto transport = std::make_shared<SmallWebRTCTransport>(connection, params);

  // The segmented STT needs VAD frames from ahead of it.
  auto vad = std::make_shared<VADProcessor>(std::make_shared<SileroVADAnalyzer>());
  auto stt = std::make_shared<WhisperCppSTTService>(WhisperCppSTTOptions{.model = models.stt});
  LLMServiceOptions llm_options{
      .system_instruction = requested_system_prompt(connection,
                                                    "You are a helpful assistant in a voice conversation. Keep your "
                                                    "answers short and don't use special characters, since they "
                                                    "will be spoken.")};
  auto llm = std::make_shared<LlamaCppLLMService>(LlamaCppLLMOptions{.model = models.llm, .llm = llm_options});
  auto tts = std::make_shared<OpenAITTSService>(OpenAITTSOptions{
      .base_url = env("TTS_BASE_URL", "http://localhost:8000/v3"),
      .model = env("TTS_MODEL", "OpenVINO/Kokoro-82M-int8-ov"),
      .voice = env("TTS_VOICE", "af_heart")});

  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams user_params;
  if (env("BACKCHANNEL", "1") != "0")
    user_params.user_turn_strategies.start = {std::make_shared<BackchannelUserTurnStartStrategy>()};
  LLMContextAggregatorPair aggregators(context, user_params);
  aggregators.user()->add_event_handler("on_user_backchannel", [](UserBackchannelMessage m) {
    logger::info("Backchannel, talking on: {}", m.content);
  });

  auto worker = std::make_shared<PipelineWorker>(
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{
          transport->input(), vad, stt, aggregators.user(), llm, tts, transport->output(), aggregators.assistant()}),
      PipelineWorkerOptions{.params = {.enable_metrics = true, .enable_usage_metrics = true}, .enable_rtvi = true});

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

Awaitable<void> serve(Models models) {
  auto ex = co_await asio::this_coro::executor;
  // No STUN server: the browser is on this machine.
  auto handler = std::make_shared<SmallWebRTCRequestHandler>(std::vector<IceServer>{});
  SmallWebRTCHttpServer server(
      handler,
      [ex, models](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
        // The session runs on its own while the answer goes back to the client.
        asio::co_spawn(ex, run_session(std::move(connection), models), asio::detached);
        co_return;
      },
      "127.0.0.1", 7860);  // localhost only: there is no authentication
  std::cout << "Waiting for a client on http://localhost:7860 (see README.md)" << std::endl;
  co_await server.run();
}

}  // namespace

int main() {
  try {
    auto llm_path = env("LLAMA_MODEL"), stt_path = env("WHISPER_MODEL");
    if (llm_path.empty() || stt_path.empty())
      throw std::runtime_error("set LLAMA_MODEL and WHISPER_MODEL to model files (see README.md)");
    int gpu_layers = std::stoi(env("LLAMA_GPU_LAYERS", "0"));
    bool whisper_gpu = env("WHISPER_GPU", "0") == "1";
    Models models{LlamaCppModel::load(llm_path, gpu_layers), WhisperCppModel::load(stt_path, whisper_gpu)};
    run_main([&] { return serve(models); });
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
