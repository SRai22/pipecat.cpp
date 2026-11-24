// ClassifierUserTurnStopStrategy: a classifier decides whether the user's turn is complete.
#include <boost/test/unit_test.hpp>

#include <chrono>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/turns/classifier_turn_stop.hpp"
#include "pipecat/turns/llm_turn_completion.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

class CountingLLM : public LLMService {
 public:
  CountingLLM() : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "CountingLLM") {}
  int inferences = 0;
  double first_inference_at = 0;

 protected:
  Awaitable<void> process_context(LLMContextPtr) override {
    if (!inferences++) first_inference_at = now();
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    co_await push_llm_text("ok");
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }
};

class ScriptedClassifier : public TurnCompletionClassifier {
 public:
  std::deque<std::string> verdicts;
  bool fail = false;
  double delay = 0;
  std::vector<std::pair<std::optional<std::string>, std::string>> asked;

  Awaitable<TurnClassification> classify(std::optional<std::string> assistant, std::string user) override {
    asked.emplace_back(assistant, user);
    if (delay > 0) co_await sleep(Seconds(delay));
    if (fail) throw ClassifierError("model unavailable");
    std::string choice = verdicts.empty() ? "complete" : verdicts.front();
    if (!verdicts.empty()) verdicts.pop_front();
    co_return TurnClassification{choice, 0.9};
  }
};

struct Run {
  std::shared_ptr<CountingLLM> llm = std::make_shared<CountingLLM>();
  std::shared_ptr<ScriptedClassifier> classifier = std::make_shared<ScriptedClassifier>();
  LLMContextPtr context = std::make_shared<LLMContext>();
  double started_at = 0;
  double latency() const { return llm->first_inference_at - started_at; }
};

/// The user says "hello", then waits `wait` seconds.
Run converse(std::function<void(Run&)> arrange, double wait, ClassifierUserTurnStopStrategy::Options options = {}) {
  Run r;
  arrange(r);
  options.context = r.context;
  UserTurnStrategies strategies;
  strategies.stop = {std::make_shared<ClassifierUserTurnStopStrategy>(r.classifier, options)};
  LLMUserAggregatorParams params;
  params.user_turn_strategies = std::move(strategies);
  LLMContextAggregatorPair pair(r.context, params);
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.user(), r.llm, pair.assistant()});
  r.started_at = now();
  run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                                                  std::make_shared<TranscriptionFrame>("hello", "user", time_now_iso8601()),
                                                  std::make_shared<VADUserStoppedSpeakingFrame>(0.2),
                                                  std::make_shared<SleepFrame>(wait)}}));
  return r;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(turn_classifier)

BOOST_AUTO_TEST_CASE(a_complete_verdict_ends_the_turn) {
  auto r = converse([](Run&) {}, 0.5);
  BOOST_TEST(r.classifier->asked.size() == 1u);
  BOOST_TEST(r.classifier->asked[0].second == "hello");
  BOOST_REQUIRE(r.llm->inferences == 1);
  BOOST_TEST(r.latency() < 0.4);
}

BOOST_AUTO_TEST_CASE(a_short_verdict_waits_for_the_timeout) {
  ClassifierUserTurnStopStrategy::Options options;
  options.short_timeout = 0.4;
  auto r = converse([](Run& r) { r.classifier->verdicts = {"short"}; }, 0.9, options);
  BOOST_REQUIRE(r.llm->inferences == 1);
  BOOST_TEST(r.latency() >= 0.4);
}

BOOST_AUTO_TEST_CASE(a_failing_classifier_ends_the_turn_at_once) {
  auto r = converse([](Run& r) { r.classifier->fail = true; }, 0.5);
  BOOST_REQUIRE(r.llm->inferences == 1);
  BOOST_TEST(r.latency() < 0.4);
}

BOOST_AUTO_TEST_CASE(a_slow_classifier_is_not_waited_for) {
  ClassifierUserTurnStopStrategy::Options options;
  options.classification_timeout = 0.1;
  auto r = converse([](Run& r) { r.classifier->delay = 2.0; r.classifier->verdicts = {"long"}; }, 0.6, options);
  BOOST_REQUIRE(r.llm->inferences == 1);
  BOOST_TEST(r.latency() < 0.5);
}

BOOST_AUTO_TEST_CASE(the_assistants_last_message_goes_to_the_classifier) {
  auto r = converse(
      [](Run& r) {
        r.context->add_message({{"role", "assistant"}, {"content", "Where to?"}});
      },
      0.5);
  BOOST_REQUIRE_EQUAL(r.classifier->asked.size(), 1u);
  BOOST_TEST(r.classifier->asked[0].first.value_or("") == "Where to?");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(turn_strategies_merge)

BOOST_AUTO_TEST_CASE(replace_keeps_the_bots_list_and_extend_joins_the_services) {
  UserTurnStrategies recommended = external_user_turn_strategies();
  auto gate_strategies = filter_incomplete_user_turn_strategies();
  UserTurnStrategiesParams replace;
  BOOST_TEST(replace.replaces_service_strategies());
  auto kept = gate_strategies.merge_with(recommended, replace);
  BOOST_TEST(kept.stop.size() == gate_strategies.stop.size());

  UserTurnStrategiesParams extend{MergeMode::Extend, MergeMode::Extend};
  auto merged = gate_strategies.merge_with(recommended, extend);
  // The service's external stop strategy, then only the gate: never the defaults filled in for the bot.
  BOOST_REQUIRE_EQUAL(merged.stop.size(), 2u);
  BOOST_TEST(merged.stop.back() == gate_strategies.stop.back());
  BOOST_TEST(merged.stop.front() == recommended.stop.front());
  BOOST_TEST(merged.start.front() == recommended.start.front());
}

BOOST_AUTO_TEST_CASE(extending_with_no_service_joins_the_defaults) {
  UserTurnStrategiesParams extend{MergeMode::Extend, MergeMode::Extend};
  auto merged = filter_incomplete_user_turn_strategies().merge_with(std::nullopt, extend);
  BOOST_TEST(merged.start.size() == 2u);
  BOOST_REQUIRE_EQUAL(merged.stop.size(), 2u);
}

BOOST_AUTO_TEST_SUITE_END()
