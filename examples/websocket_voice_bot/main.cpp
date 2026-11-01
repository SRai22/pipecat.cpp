// A voice bot served over a WebSocket: Deepgram STT -> OpenAI LLM -> Cartesia TTS.
//
// Environment: DEEPGRAM_API_KEY, OPENAI_API_KEY, CARTESIA_API_KEY, and
// optionally CARTESIA_VOICE_ID. Connect a Pipecat client using the protobuf
// serializer to ws://localhost:8765.

#include <cstdlib>
#include <iostream>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/serializers/protobuf.hpp"
#include "pipecat/services/cartesia/tts.hpp"
#include "pipecat/services/deepgram/stt.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/transports/websocket/server.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

Awaitable<void> run_bot() {
  WebsocketServerParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  params.serializer = std::make_shared<ProtobufFrameSerializer>();
  auto transport = std::make_shared<WebsocketServerTransport>(params, "0.0.0.0", 8765);

  auto stt = std::make_shared<DeepgramSTTService>(DeepgramSTTOptions{.api_key = env("DEEPGRAM_API_KEY")});
  auto llm = std::make_shared<OpenAILLMService>(OpenAILLMOptions{
      .api_key = env("OPENAI_API_KEY"),
      .llm = {.system_instruction = "You are a helpful assistant in a voice conversation. Keep your answers short "
                                    "and don't use special characters, since they will be spoken."}});
  auto tts = std::make_shared<CartesiaTTSService>(CartesiaTTSOptions{
      .api_key = env("CARTESIA_API_KEY"), .voice_id = env("CARTESIA_VOICE_ID", "71a7ad14-091c-4e8e-a314-022ece01c121")});

  llm->register_function("get_current_time", [](FunctionCallParams& p) -> Awaitable<void> {
    co_await p.result_callback(json::object{{"time", time_now_iso8601()}}, std::nullopt);
  });
  FunctionSchema time_fn{.name = "get_current_time", .description = "Get the current UTC time."};

  auto context = std::make_shared<LLMContext>(json::array{}, std::make_shared<ToolsSchema>(std::vector{time_fn}));
  LLMContextAggregatorPair aggregators(context, {.vad_analyzer = std::make_shared<SileroVADAnalyzer>()});

  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{
      transport->input(), stt, aggregators.user(), llm, tts, transport->output(), aggregators.assistant()});

  auto worker = std::make_shared<PipelineWorker>(
      pipeline, PipelineWorkerOptions{.params = {.enable_metrics = true, .enable_usage_metrics = true},
                                      .enable_rtvi = true});

  transport->add_event_handler("on_client_connected", [&](std::string remote) -> Awaitable<void> {
    logger::info("Client connected: {}", remote);
    context->add_message({{"role", "user"}, {"content", "Say hello and briefly introduce yourself."}});
    co_await worker->queue_frame(std::make_shared<LLMRunFrame>());
  });
  transport->add_event_handler("on_client_disconnected", [&](std::string) -> Awaitable<void> {
    co_await worker->cancel("client disconnected");
  });

  WorkerRunner runner(co_await asio::this_coro::executor);
  co_await runner.add_worker(worker);
  co_await runner.run();
}

}  // namespace

int main() {
  try {
    run_main(run_bot);
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
