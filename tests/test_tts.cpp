#include <boost/test/unit_test.hpp>

#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Returns 10ms of silence per sentence, synchronously (like an HTTP TTS).
class MockTTSService : public TTSService {
 public:
  MockTTSService() : TTSService(json::object{{"voice", "mock"}}, {}, "MockTTSService") {}
  std::vector<std::string> spoken;

  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override {
    spoken.push_back(text);
    co_await append_audio(context_id, std::string(sample_rate() / 100 * 2, '\0'));
  }
};

/// Sends audio later from a task of its own (like a WebSocket TTS), and only
/// completes the context when flushed.
class MockStreamingTTSService : public TTSService {
 public:
  MockStreamingTTSService() : TTSService(json::object{}, {}, "MockStreamingTTSService") {}
  std::vector<std::string> interrupted;
  double audio_delay = 0.05;

  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override {
    create_task(deliver(context_id), "deliver");
    co_return;
  }
  Awaitable<void> flush_audio(const std::string& context_id) override {
    create_task(finish(context_id), "finish");
    co_return;
  }
  Awaitable<void> on_audio_context_interrupted(const std::string& context_id) override {
    interrupted.push_back(context_id);
    co_return;
  }

 private:
  Awaitable<void> deliver(std::string id) {
    co_await sleep(Seconds(audio_delay));
    co_await append_audio(id, std::string(320, '\0'));
  }
  Awaitable<void> finish(std::string id) {
    co_await sleep(Seconds(0.1));
    co_await remove_audio_context(id);
  }
};

std::vector<FramePtr> llm_response(std::vector<std::string> tokens) {
  std::vector<FramePtr> frames{std::make_shared<LLMFullResponseStartFrame>()};
  for (auto& t : tokens) frames.push_back(std::make_shared<LLMTextFrame>(t));
  frames.push_back(std::make_shared<LLMFullResponseEndFrame>());
  return frames;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(tts)

BOOST_AUTO_TEST_CASE(speaks_sentences_in_order) {
  auto tts = std::make_shared<MockTTSService>();
  auto frames = llm_response({"Hello ", "there. ", "How are ", "you?"});
  run_sync(run_test(tts, {.frames_to_send = frames,
                          .expected_down_frames = std::vector{
                              frame_type<TTSMetadataFrame>(), frame_type<LLMFullResponseStartFrame>(), frame_type<TTSStartedFrame>(),
                              frame_type<TTSAudioRawFrame>(), frame_type<TTSTextFrame>(), frame_type<TTSAudioRawFrame>(),
                              frame_type<TTSTextFrame>(), frame_type<TTSStoppedFrame>(),
                              frame_type<LLMFullResponseEndFrame>()}}));
  BOOST_REQUIRE_EQUAL(tts->spoken.size(), 2u);
  BOOST_TEST(tts->spoken[0] == "Hello there.");
  BOOST_TEST(tts->spoken[1] == "How are you?");
}

BOOST_AUTO_TEST_CASE(speak_frame_is_its_own_turn) {
  auto tts = std::make_shared<MockTTSService>();
  auto result = run_sync(run_test(tts, {.frames_to_send = {std::make_shared<TTSSpeakFrame>("Welcome!")},
                                        .expected_down_frames = std::vector{
                                            frame_type<TTSMetadataFrame>(), frame_type<TTSStartedFrame>(), frame_type<TTSAudioRawFrame>(),
                                            frame_type<TTSTextFrame>(), frame_type<TTSStoppedFrame>()}}));
}

BOOST_AUTO_TEST_CASE(streaming_audio_keeps_order) {
  auto tts = std::make_shared<MockStreamingTTSService>();
  auto frames = llm_response({"One. ", "Two."});
  auto result = run_sync(run_test(tts, {.frames_to_send = frames}));
  // Audio arrives after the end of the response, but leaves before it.
  size_t end_index = 0, last_audio = 0;
  for (size_t i = 0; i < result.down.size(); ++i) {
    if (is<TTSAudioRawFrame>(result.down[i])) last_audio = i;
    if (is<LLMFullResponseEndFrame>(result.down[i])) end_index = i;
  }
  BOOST_TEST(last_audio > 0u);
  BOOST_TEST(end_index > last_audio);
}

BOOST_AUTO_TEST_CASE(interruption_cancels_contexts) {
  auto tts = std::make_shared<MockStreamingTTSService>();
  tts->audio_delay = 0.3;  // wide margin: the interruption must come first even on a loaded machine
  std::vector<FramePtr> frames{std::make_shared<LLMFullResponseStartFrame>(), std::make_shared<LLMTextFrame>("One. "),
                               std::make_shared<LLMTextFrame>("Two"), std::make_shared<SleepFrame>(0.01),
                               std::make_shared<InterruptionFrame>(), std::make_shared<SleepFrame>(0.5)};
  auto result = run_sync(run_test(tts, {.frames_to_send = frames}));
  BOOST_TEST(tts->interrupted.size() == 1u);
  for (auto& f : result.down) BOOST_TEST(!is<TTSAudioRawFrame>(f));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(tts_regressions)

// A streaming TTS that never completes its contexts on its own.
class StuckTTSService : public TTSService {
 public:
  StuckTTSService() : TTSService(json::object{}, {.stop_frame_timeout_s = 30}, "StuckTTSService") {}
  Awaitable<void> run_tts(const std::string&, const std::string&) override { co_return; }
  Awaitable<void> flush_audio(const std::string&) override { co_return; }
};

/// Passes frames on, and interrupts shortly after an EndFrame goes by (as a
/// user speaking during the bot's last words would).
class InterruptAfterEnd : public FrameProcessor {
 public:
  InterruptAfterEnd() : FrameProcessor({}, "InterruptAfterEnd") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    co_await push_frame(frame, direction);
    if (is<EndFrame>(frame)) create_task(interrupt(), "interrupt");
  }

 private:
  Awaitable<void> interrupt() {
    co_await sleep(Seconds(0.1));
    co_await push_frame(std::make_shared<InterruptionFrame>());
  }
};

BOOST_AUTO_TEST_CASE(interruption_during_end_drain_does_not_hang) {
  auto pipeline = std::make_shared<Pipeline>(
      std::vector<FrameProcessorPtr>{std::make_shared<InterruptAfterEnd>(), std::make_shared<StuckTTSService>()});
  auto start = std::chrono::steady_clock::now();
  run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<TTSSpeakFrame>("Hello.")}}));
  BOOST_TEST((std::chrono::steady_clock::now() - start < std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(plain_text_then_llm_response_both_play) {
  auto tts = std::make_shared<MockTTSService>();
  std::vector<FramePtr> frames{std::make_shared<TextFrame>("Hi there. How are you? ")};
  for (auto& f : llm_response({"Fine. ", "Thanks."})) frames.push_back(f);
  frames.push_back(std::make_shared<SleepFrame>(0.1));
  auto result = run_sync(run_test(tts, {.frames_to_send = frames}));
  int audio = 0;
  bool end_seen = false;
  for (auto& f : result.down) {
    audio += is<TTSAudioRawFrame>(f);
    end_seen |= is<LLMFullResponseEndFrame>(f);
  }
  BOOST_TEST(audio >= 3);
  BOOST_TEST(end_seen);
}

BOOST_AUTO_TEST_SUITE_END()
