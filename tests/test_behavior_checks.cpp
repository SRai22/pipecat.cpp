#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// A frame no built-in processor knows, pushed upstream by an application processor.
struct PairUpdatedFrame : ControlFrame {
  PIPECAT_FRAME_INLINE(PairUpdatedFrame)
};

/// Awaits a long operation inside process_frame for a text frame saying "slow".
class SlowProcessor : public FrameProcessor {
 public:
  SlowProcessor() : FrameProcessor({}, "SlowProcessor") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    auto* text = frame_cast<TextFrame>(frame);
    if (text && text->text == "slow") {
      started = true;
      co_await sleep(Seconds(5));
      finished = true;  // not reached when an interruption cancels the wait
    }
    co_await push_frame(frame, direction);
  }

  bool started = false;
  bool finished = false;
};

/// Pushes a PairUpdatedFrame upstream when it sees text.
class UpstreamPusher : public FrameProcessor {
 public:
  UpstreamPusher() : FrameProcessor({}, "UpstreamPusher") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (is<TextFrame>(frame)) co_await push_frame(std::make_shared<PairUpdatedFrame>(), FrameDirection::Upstream);
    co_await push_frame(frame, direction);
  }
};

/// Consumes PairUpdatedFrame, passes everything else on.
class UpstreamConsumer : public FrameProcessor {
 public:
  UpstreamConsumer() : FrameProcessor({}, "UpstreamConsumer") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (is<PairUpdatedFrame>(frame)) {
      ++consumed;
      co_return;
    }
    co_await push_frame(frame, direction);
  }
  int consumed = 0;
};

/// A TTS service whose provider never sends audio.
class SilentTTSService : public TTSService {
 public:
  SilentTTSService() : TTSService(json::object{}, TTSServiceOptions{.stop_frame_timeout_s = 0.2}, "SilentTTSService") {}
  Awaitable<void> run_tts(const std::string&, const std::string&) override { co_return; }
};

template <typename T>
size_t count_in(const std::vector<FramePtr>& frames) {
  return static_cast<size_t>(std::ranges::count_if(frames, [](const FramePtr& f) { return is<T>(f); }));
}

}  // namespace

BOOST_AUTO_TEST_SUITE(behavior_checks)

BOOST_AUTO_TEST_CASE(an_interruption_cancels_an_in_flight_process_frame_and_later_frames_get_through) {
  auto slow = std::make_shared<SlowProcessor>();
  auto result = run_sync(run_test(
      slow, {.frames_to_send = {std::make_shared<TextFrame>("slow"), std::make_shared<SleepFrame>(0.5),
                                std::make_shared<InterruptionFrame>(), std::make_shared<TextFrame>("after"),
                                std::make_shared<SleepFrame>(0.5)}}));
  BOOST_TEST(slow->started);
  BOOST_TEST(!slow->finished);
  std::vector<std::string> texts;
  for (auto& f : result.down)
    if (auto* t = frame_cast<TextFrame>(f)) texts.push_back(t->text);
  BOOST_TEST(texts == std::vector<std::string>{"after"}, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(a_custom_control_frame_pushed_upstream_reaches_the_processor_that_consumes_it) {
  auto consumer = std::make_shared<UpstreamConsumer>();
  std::vector<FrameProcessorPtr> processors{consumer, std::make_shared<UpstreamPusher>()};
  auto pipeline = std::make_shared<Pipeline>(processors);
  auto result = run_sync(run_test(
      pipeline, {.frames_to_send = {std::make_shared<TextFrame>("hi"), std::make_shared<SleepFrame>(0.5)}}));
  BOOST_TEST(consumer->consumed == 1);
  BOOST_TEST(count_in<PairUpdatedFrame>(result.up) == 0u);  // consumed, not passed on to the pipeline's source
  BOOST_TEST(count_in<TextFrame>(result.down) == 1u);
}

BOOST_AUTO_TEST_CASE(a_tts_turn_with_text_but_no_audio_does_not_hold_up_the_response_end_and_reports_one_silent_context) {
  auto tts = std::make_shared<SilentTTSService>();
  auto result = run_sync(run_test(
      tts, {.frames_to_send = {std::make_shared<LLMFullResponseStartFrame>(), std::make_shared<LLMTextFrame>("Hello there."),
                               std::make_shared<LLMFullResponseEndFrame>(), std::make_shared<SleepFrame>(1.0)}}));
  BOOST_TEST(count_in<LLMFullResponseEndFrame>(result.down) == 1u);
  BOOST_TEST(count_in<TTSAudioRawFrame>(result.down) == 0u);
  // The text was never spoken, so it is not added to the context.
  BOOST_TEST(count_in<TTSTextFrame>(result.down) == 0u);
  // A single silent context is a recoverable error: the service stays usable.
  BOOST_TEST(count_in<ErrorFrame>(result.up) == 1u);
  BOOST_TEST(tts->is_usable());
}

BOOST_AUTO_TEST_CASE(three_silent_contexts_in_a_row_make_the_service_unusable) {
  auto tts = std::make_shared<SilentTTSService>();
  std::vector<FramePtr> frames;
  for (int i = 0; i < 3; ++i) {
    frames.push_back(std::make_shared<LLMFullResponseStartFrame>());
    frames.push_back(std::make_shared<LLMTextFrame>("Hello there."));
    frames.push_back(std::make_shared<LLMFullResponseEndFrame>());
    frames.push_back(std::make_shared<SleepFrame>(0.6));
  }
  auto result = run_sync(run_test(tts, {.frames_to_send = std::move(frames)}));
  BOOST_TEST(count_in<ErrorFrame>(result.up) == 3u);
  BOOST_TEST(!tts->is_usable());
}

BOOST_AUTO_TEST_SUITE_END()
