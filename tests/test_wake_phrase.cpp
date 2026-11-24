// WakePhraseUserTurnStartStrategy: no turn starts until the wake phrase is heard.
#include <boost/test/unit_test.hpp>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/turns/wake_phrase_turn_start.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

class CountingLLM : public LLMService {
 public:
  CountingLLM() : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "CountingLLM") {}
  int inferences = 0;

 protected:
  Awaitable<void> process_context(LLMContextPtr) override {
    ++inferences;
    co_return;
  }
};

struct Run {
  std::shared_ptr<CountingLLM> llm = std::make_shared<CountingLLM>();
  std::shared_ptr<WakePhraseUserTurnStartStrategy> wake;
  LLMContextPtr context = std::make_shared<LLMContext>();
  std::vector<std::string> detected;
  int timeouts = 0;
};

Run run_wake(WakePhraseUserTurnStartStrategy::Options options, std::vector<FramePtr> frames) {
  Run r;
  r.wake = std::make_shared<WakePhraseUserTurnStartStrategy>(std::move(options));
  r.wake->add_event_handler("on_wake_phrase_detected", [&r](std::string phrase) { r.detected.push_back(phrase); });
  r.wake->add_event_handler("on_wake_phrase_timeout", [&r] { ++r.timeouts; });
  UserTurnStrategies strategies;
  strategies.start = {r.wake};
  strategies.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(0.1, false)};
  LLMUserAggregatorParams params;
  params.user_turn_strategies = std::move(strategies);
  auto user = std::make_shared<LLMUserAggregator>(r.context, params);
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{user, r.llm});
  run_sync(run_test(pipeline, {.frames_to_send = std::move(frames)}));
  return r;
}

FramePtr said(const std::string& text) { return std::make_shared<TranscriptionFrame>(text, "user", time_now_iso8601()); }

}  // namespace

BOOST_AUTO_TEST_SUITE(wake_phrase)

BOOST_AUTO_TEST_CASE(speech_before_the_wake_phrase_starts_nothing_and_is_dropped) {
  auto r = run_wake({.phrases = {"hey pipecat"}},
                    {said("what time is it"), std::make_shared<SleepFrame>(0.4), said("Hey, Pipecat! what's the weather"),
                     std::make_shared<SleepFrame>(0.6)});
  BOOST_TEST(r.detected == std::vector<std::string>{"hey pipecat"}, boost::test_tools::per_element());
  BOOST_TEST(r.llm->inferences == 1);
  BOOST_REQUIRE_EQUAL(r.context->messages().size(), 1u);
  auto content = std::string(r.context->messages()[0].as_object().at("content").as_string());
  BOOST_TEST(content.find("what time is it") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(no_wake_phrase_means_no_turn) {
  auto r = run_wake({.phrases = {"hey pipecat"}}, {said("hello there"), std::make_shared<SleepFrame>(0.6)});
  BOOST_TEST(r.llm->inferences == 0);
  BOOST_TEST((r.wake->state() == WakePhraseUserTurnStartStrategy::State::Idle));
}

BOOST_AUTO_TEST_CASE(a_phrase_split_across_transcripts_is_heard) {
  auto r = run_wake({.phrases = {"hey pipecat"}},
                    {said("hey"), std::make_shared<SleepFrame>(0.1), said("pipecat"), std::make_shared<SleepFrame>(0.6)});
  BOOST_TEST(r.detected.size() == 1u);
}

BOOST_AUTO_TEST_CASE(the_strategy_goes_back_to_idle_after_the_timeout) {
  auto r = run_wake({.phrases = {"hey pipecat"}, .timeout = 0.3},
                    {said("hey pipecat"), std::make_shared<SleepFrame>(1.0)});
  BOOST_TEST(r.timeouts == 1);
  BOOST_TEST((r.wake->state() == WakePhraseUserTurnStartStrategy::State::Idle));
}

BOOST_AUTO_TEST_CASE(blank_phrases_are_ignored_and_punctuation_stripped) {
  BOOST_TEST(WakePhraseUserTurnStartStrategy::strip_punctuation("Hey, Pipecat!") == "hey pipecat");
  auto r = run_wake({.phrases = {"  ...  ", "ok pipecat"}}, {said("OK pipecat"), std::make_shared<SleepFrame>(0.5)});
  BOOST_TEST(r.detected.size() == 1u);
}

BOOST_AUTO_TEST_SUITE_END()
