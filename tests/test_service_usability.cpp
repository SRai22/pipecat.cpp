// STT and TTS services do no work while unusable, and pick up again when usable.
#include <boost/test/unit_test.hpp>

#include <algorithm>

#include "pipecat/services/stt_service.hpp"
#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

class CountingSTT : public STTService {
 public:
  CountingSTT() : STTService(json::object{}, STTServiceOptions{}, "CountingSTT") {}
  Awaitable<void> run_stt(const std::string&) override {
    ++calls;
    co_return;
  }
  int calls = 0;
};

class CountingTTS : public TTSService {
 public:
  CountingTTS() : TTSService(json::object{}, TTSServiceOptions{.stop_frame_timeout_s = 0.2}, "CountingTTS") {}
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override {
    texts.push_back(text);
    co_await append_audio(context_id, std::string(480, '\0'));
    co_await remove_audio_context(context_id);
  }
  std::vector<std::string> texts;
};

FramePtr audio() { return std::make_shared<InputAudioRawFrame>(std::string(3200, '\0'), 16000, 1); }

template <typename T>
size_t count_in(const std::vector<FramePtr>& frames) {
  return static_cast<size_t>(std::ranges::count_if(frames, [](const FramePtr& f) { return is<T>(f); }));
}

std::vector<FramePtr> one_response(const std::string& text) {
  return {std::make_shared<LLMFullResponseStartFrame>(), std::make_shared<LLMTextFrame>(text),
          std::make_shared<LLMFullResponseEndFrame>(), std::make_shared<SleepFrame>(0.5)};
}

}  // namespace

BOOST_AUTO_TEST_SUITE(service_usability)

BOOST_AUTO_TEST_CASE(an_unusable_stt_service_sends_no_audio) {
  auto stt = std::make_shared<CountingSTT>();
  run_sync([&]() -> Awaitable<void> {
    co_await stt->set_usable(false);
    std::vector<FramePtr> frames{audio(), audio(), std::make_shared<SleepFrame>(0.2)};
    co_await run_test(stt, {.frames_to_send = std::move(frames)});
  }());
  BOOST_TEST(stt->calls == 0);
}

BOOST_AUTO_TEST_CASE(an_stt_service_works_again_once_usable) {
  auto stt = std::make_shared<CountingSTT>();
  run_sync([&]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    co_await stt->set_usable(false);
    asio::co_spawn(
        ex,
        [&]() -> Awaitable<void> {
          co_await sleep(Seconds(0.3));
          co_await stt->set_usable(true);
        },
        asio::detached);
    std::vector<FramePtr> frames{audio(), std::make_shared<SleepFrame>(0.6), audio(),
                                 std::make_shared<SleepFrame>(0.2)};
    co_await run_test(stt, {.frames_to_send = std::move(frames)});
  }());
  BOOST_TEST(stt->calls == 1);
}

BOOST_AUTO_TEST_CASE(an_unusable_tts_service_completes_the_turn_without_audio_or_metrics) {
  auto tts = std::make_shared<CountingTTS>();
  RunTestResult result;
  run_sync([&]() -> Awaitable<void> {
    co_await tts->set_usable(false);
    RunTestOptions options;
    options.frames_to_send = one_response("Hello there.");
    options.pipeline_params.enable_metrics = true;
    options.pipeline_params.enable_usage_metrics = true;
    result = co_await run_test(tts, std::move(options));
  }());
  BOOST_TEST(tts->texts.empty());
  BOOST_TEST(count_in<TTSAudioRawFrame>(result.down) == 0u);
  // The worker's initial report carries zeroed TTFB data; a measurement or usage would be a real one.
  for (auto& f : result.down)
    if (auto* m = frame_cast<MetricsFrame>(f))
      for (auto& d : m->data) {
        if (auto* ttfb = dynamic_cast<TTFBMetricsData*>(d.get())) BOOST_TEST(ttfb->value == 0.0);
        BOOST_TEST(dynamic_cast<TTSUsageMetricsData*>(d.get()) == nullptr);
      }
  BOOST_TEST(count_in<LLMFullResponseEndFrame>(result.down) == 1u);
  BOOST_TEST(count_in<TTSStoppedFrame>(result.down) == 1u);
}

BOOST_AUTO_TEST_CASE(a_tts_service_speaks_again_once_usable) {
  auto tts = std::make_shared<CountingTTS>();
  RunTestResult result;
  run_sync([&]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    co_await tts->set_usable(false);
    asio::co_spawn(
        ex,
        [&]() -> Awaitable<void> {
          co_await sleep(Seconds(0.25));
          co_await tts->set_usable(true);
        },
        asio::detached);
    auto frames = one_response("Skipped sentence.");
    for (auto& f : one_response("Spoken sentence.")) frames.push_back(f);
    result = co_await run_test(tts, {.frames_to_send = std::move(frames)});
  }());
  BOOST_REQUIRE_EQUAL(tts->texts.size(), 1u);
  BOOST_TEST(tts->texts[0].find("Spoken sentence") != std::string::npos);
  BOOST_TEST(count_in<TTSAudioRawFrame>(result.down) >= 1u);
}

BOOST_AUTO_TEST_SUITE_END()
