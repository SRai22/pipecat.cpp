// A voice bot on the local microphone and speakers:
// ElevenLabs STT -> Gemini LLM -> ElevenLabs TTS.
//
// Environment: ELEVENLABS_API_KEY, GEMINI_API_KEY, and optionally ELEVENLABS_VOICE_ID.
// Use headphones, or the bot hears itself.

#include <cstdlib>
#include <iostream>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/elevenlabs/stt.hpp"
#include "pipecat/services/elevenlabs/tts.hpp"
#include "pipecat/services/google/llm.hpp"
#include "pipecat/transports/local/audio.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

Awaitable<void> run_bot() {
  LocalAudioTransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  LocalAudioTransport transport(params);

  auto stt = std::make_shared<ElevenLabsRealtimeSTTService>(ElevenLabsRealtimeSTTOptions{.api_key = env("ELEVENLABS_API_KEY")});
  auto llm = std::make_shared<GeminiLLMService>(GeminiLLMOptions{
      .api_key = env("GEMINI_API_KEY"),
      .llm = {.system_instruction = "You are a helpful assistant in a voice conversation. Keep your answers short "
                                    "and don't use special characters, since they will be spoken."}});
  auto tts = std::make_shared<ElevenLabsTTSService>(ElevenLabsTTSOptions{
      .api_key = env("ELEVENLABS_API_KEY"), .voice_id = env("ELEVENLABS_VOICE_ID", "21m00Tcm4TlvDq8ikWAM")});

  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair aggregators(context, {.vad_analyzer = std::make_shared<SileroVADAnalyzer>()});

  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{
      transport.input(), stt, aggregators.user(), llm, tts, transport.output(), aggregators.assistant()});
  auto worker = std::make_shared<PipelineWorker>(pipeline);

  context->add_message({{"role", "user"}, {"content", "Say hello and briefly introduce yourself."}});
  co_await worker->queue_frame(std::make_shared<LLMRunFrame>());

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
