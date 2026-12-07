// A voice bot that can see: ask about what is in front of this computer's camera and it answers aloud.
// browser mic -> whisper.cpp (in this process) -> SmolVLM2 with the camera frame (llama-server) -> Kokoro -> browser.
//
// Environment: WHISPER_MODEL (a ggml-*.bin file) is required; VLM_BASE_URL, CAMERA (an index, file or URL), TTS_BASE_URL,
// TTS_MODEL, TTS_VOICE and BOT_PORT are optional. README.md here starts the servers.
// Needs a build with -DPIPECAT_WITH_WEBRTC=ON -DPIPECAT_WITH_OPENCV=ON -DPIPECAT_WITH_WHISPER=ON.

#include <cstdlib>
#include <iostream>
#include <stdexcept>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/audio/vad_processor.hpp"
#include "pipecat/processors/video/video_capture_processor.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/services/openai/tts.hpp"
#include "pipecat/services/whispercpp/stt.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/utils/image.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

/// Sends the model each question with the newest camera frame, and nothing from earlier turns: a small
/// vision model does better so, and old images would otherwise be resent every turn.
class AskAboutFrame : public FrameProcessor {
 public:
  AskAboutFrame() : FrameProcessor({}, "AskAboutFrame") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto image = frame_ptr_cast<UserImageRawFrame>(frame)) {
      latest_ = image;  // kept here, not passed on
      co_return;
    }
    auto* turn = frame_cast<LLMContextFrame>(frame);
    if (!turn || direction != FrameDirection::Downstream) {
      co_await push_frame(frame, direction);
      co_return;
    }
    if (!latest_) {
      co_await push_frame(std::make_shared<TTSSpeakFrame>("I can't see the camera.", false));
      co_return;
    }
    auto question = standard_message_text(turn->context->messages().back().as_object());
    auto encoded = co_await to_thread(
        [image = latest_] { return encode_image(image->image, image->size, image->format); });
    auto context = std::make_shared<LLMContext>();
    context->add_message(LLMContext::create_image_message(encoded.data, encoded.mime_type, question));
    logger::info("Asking about the camera: {}", question);
    co_await push_frame(std::make_shared<LLMContextFrame>(context));
  }

 private:
  std::shared_ptr<UserImageRawFrame> latest_;
};

/// The system prompt a client asked for in its start request (`{"system_prompt": "..."}`), or `fallback`. It comes
/// from the client, so it must be a string of reasonable size.
std::string requested_system_prompt(const std::shared_ptr<SmallWebRTCConnection>& connection, const std::string& fallback) {
  const auto& data = connection->request_data();
  if (!data.is_object()) return fallback;
  auto* v = data.as_object().if_contains("system_prompt");
  if (!v || !v->is_string() || v->as_string().empty() || v->as_string().size() > 4000) return fallback;
  return std::string(v->as_string());
}

/// One client's session: its own transport, pipeline and runner, until the client leaves.
Awaitable<void> run_session(std::shared_ptr<SmallWebRTCConnection> connection,
                            std::shared_ptr<WhisperCppModel> whisper) {
  TransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  auto transport = std::make_shared<SmallWebRTCTransport>(connection, params);

  auto source = env("CAMERA", "0");
  VideoCaptureOptions camera_options{.source = source, .framerate = 2};
  if (source.find_first_not_of("0123456789") == std::string::npos) camera_options.source = std::stoi(source);
  auto camera = std::make_shared<VideoCaptureProcessor>(camera_options);

  // The segmented STT needs VAD frames from ahead of it.
  auto vad = std::make_shared<VADProcessor>(std::make_shared<SileroVADAnalyzer>());
  auto stt = std::make_shared<WhisperCppSTTService>(WhisperCppSTTOptions{.model = whisper});
  // llama-server serves the one model it was started with, whatever name is sent.
  auto llm = std::make_shared<OpenAILLMService>(OpenAILLMOptions{
      .base_url = env("VLM_BASE_URL", "http://localhost:8002/v1"),
      .model = "smolvlm2",
      .llm = {.system_instruction = requested_system_prompt(connection, "Answer the question about the image in one short sentence.")}});
  auto tts = std::make_shared<OpenAITTSService>(OpenAITTSOptions{
      .base_url = env("TTS_BASE_URL", "http://localhost:8000/v3"),
      .model = env("TTS_MODEL", "OpenVINO/Kokoro-82M-int8-ov"),
      .voice = env("TTS_VOICE", "af_heart")});

  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair aggregators(context);

  auto worker = std::make_shared<PipelineWorker>(
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{
          transport->input(), camera, vad, stt, aggregators.user(), std::make_shared<AskAboutFrame>(), llm, tts,
          transport->output(), aggregators.assistant()}),
      PipelineWorkerOptions{.params = {.enable_metrics = true, .enable_usage_metrics = true}, .enable_rtvi = true});

  transport->add_event_handler("on_client_connected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client connected: {}", pc_id);
    co_await worker->queue_frame(std::make_shared<TTSSpeakFrame>("Hello. Ask me what I can see.", false));
  });
  transport->add_event_handler("on_client_disconnected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client {} disconnected", pc_id);
    co_await worker->cancel("client disconnected");
  });

  WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
  co_await runner.add_worker(worker);
  co_await runner.run();
}

Awaitable<void> serve(std::shared_ptr<WhisperCppModel> whisper, unsigned short port) {
  auto ex = co_await asio::this_coro::executor;
  // No STUN server: the browser is on this machine.
  auto handler = std::make_shared<SmallWebRTCRequestHandler>(std::vector<IceServer>{});
  SmallWebRTCHttpServer server(
      handler,
      [ex, whisper](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
        // The session runs on its own while the answer goes back to the client.
        asio::co_spawn(ex, run_session(std::move(connection), whisper), asio::detached);
        co_return;
      },
      "127.0.0.1", port);  // localhost only: there is no authentication
  std::cout << "Waiting for a client on http://localhost:" << port << " (see README.md)" << std::endl;
  co_await server.run();
}

}  // namespace

int main() {
  try {
    auto path = env("WHISPER_MODEL");
    if (path.empty()) throw std::runtime_error("set WHISPER_MODEL to a ggml-*.bin file (see README.md)");
    auto whisper = WhisperCppModel::load(path, env("WHISPER_GPU", "0") == "1");
    auto port = static_cast<unsigned short>(std::stoi(env("BOT_PORT", "7860")));
    run_main([&] { return serve(whisper, port); });
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
