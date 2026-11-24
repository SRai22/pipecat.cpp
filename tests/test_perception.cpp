// Perception (how the user spoke), diarization speakers, and the expression metadata frames.
#include <boost/test/unit_test.hpp>

#include "pipecat/expressive/instructions.hpp"
#include "pipecat/expressive/perception.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/services/stt_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

PerceptionSignal tone(std::vector<std::pair<std::string, double>> labels) {
  return {"tone", std::move(labels), std::nullopt};
}
PerceptionSignal rate(double value) { return {"speech_rate", {}, value}; }

class DiarizingSTT : public STTService {
 public:
  DiarizingSTT() : STTService(json::object{}, STTServiceOptions{}, "DiarizingSTT") {}
  Awaitable<void> run_stt(const std::string&) override { co_return; }
  using STTService::push_transcription;
  using STTService::speaker_for;
};

class RecordingLLM : public LLMService {
 public:
  RecordingLLM()
      : LLMService(json::object{{"model", "mock"}}, {.expression_policy = ExpressionPolicy{}},
                   std::make_unique<OpenAILLMAdapter>(), "RecordingLLM") {}
  std::optional<std::string> seen_instruction;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    seen_instruction = invocation_params(*context).system_instruction;
    co_return;
  }
};

/// Runs a turn through a user aggregator with the transcript `perception`, returning the context.
LLMContextPtr converse(bool expressive, std::vector<PerceptionSignal> perception,
                       std::optional<UserTurnStoppedMessage>* stopped = nullptr) {
  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.expressive = expressive;
  params.user_turn_strategies.start = {std::make_shared<VADUserTurnStartStrategy>()};
  params.user_turn_strategies.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(0.1)};
  auto user = std::make_shared<LLMUserAggregator>(context, params);
  user->add_event_handler("on_user_turn_stopped", [stopped](UserTurnStoppedMessage m) {
    if (stopped) *stopped = std::move(m);
  });
  auto transcript = std::make_shared<TranscriptionFrame>("I am late", "user", time_now_iso8601());
  transcript->perception = std::move(perception);
  run_sync(run_test(user, {.frames_to_send = {std::make_shared<VADUserStartedSpeakingFrame>(0.2), transcript,
                                              std::make_shared<VADUserStoppedSpeakingFrame>(0.2),
                                              std::make_shared<SleepFrame>(0.6)}}));
  return context;
}

std::string first_content(const LLMContextPtr& context) {
  return std::string(context->messages().at(0).as_object().at("content").as_string());
}

}  // namespace

BOOST_AUTO_TEST_SUITE(perception)

BOOST_AUTO_TEST_CASE(a_reading_is_formatted_as_categories_in_brackets) {
  BOOST_TEST(format_perception({tone({{"frustrated", 0.86}, {"neutral", 0.1}}), rate(4.1)}) ==
             "([tone frustrated=0.86, neutral=0.10],[speech_rate value=4.1])");
}

BOOST_AUTO_TEST_CASE(merging_keeps_the_higher_of_each_signal) {
  auto merged = merge_perception(std::vector<PerceptionSignal>{tone({{"calm", 0.3}, {"tense", 0.5}}), rate(3.0)},
                                 {tone({{"calm", 0.6}, {"angry", 0.2}}), rate(2.0), {"volume", {}, 0.5}});
  BOOST_REQUIRE_EQUAL(merged.size(), 3u);
  BOOST_TEST(merged[0].name == "tone");
  BOOST_REQUIRE_EQUAL(merged[0].labels.size(), 3u);
  BOOST_TEST(merged[0].labels[0].first == "calm");  // 0.6 now outranks tense
  BOOST_TEST(merged[0].labels[0].second == 0.6);
  BOOST_TEST(merged[0].labels[1].first == "tense");
  BOOST_TEST(merged[0].labels[2].first == "angry");
  BOOST_TEST(*merged[1].value == 3.0);
  BOOST_TEST(merged[2].name == "volume");
}

BOOST_AUTO_TEST_CASE(capabilities_merge_labels_and_keep_the_first_description) {
  PerceptionCapabilities a{{{"tone", "", {"calm"}}}};
  PerceptionCapabilities b{{{"tone", "how the user sounds", {"calm", "angry"}}, {"speech_rate", "words per second", {}}}};
  auto merged = a.merge(b);
  BOOST_REQUIRE_EQUAL(merged.signals.size(), 2u);
  BOOST_TEST(merged.signals[0].labels == (std::vector<std::string>{"calm", "angry"}));
  BOOST_TEST(merged.signals[0].description == "how the user sounds");
}

BOOST_AUTO_TEST_CASE(instructions_teach_how_to_read_the_signals) {
  PerceptionCapabilities signals{{{"tone", "", {"calm", "angry"}}, {"speech_rate", "words per second.", {}}}};
  auto text = expression_instructions(std::nullopt, {}, signals);
  BOOST_REQUIRE(text);
  BOOST_TEST(text->find("RCS readings") != std::string::npos);
  BOOST_TEST(text->find("- tone: calm, angry.") != std::string::npos);
  BOOST_TEST(text->find("- speech_rate: words per second.") != std::string::npos);
  BOOST_TEST(!expression_instructions(std::nullopt, {}, std::nullopt));
}

BOOST_AUTO_TEST_CASE(the_llm_is_taught_the_signals_a_perception_frame_declares) {
  auto llm = std::make_shared<RecordingLLM>();
  auto declared = std::make_shared<PerceptionMetadataFrame>();
  declared->perception = PerceptionCapabilities{{{"tone", "", {"calm"}}}};
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Hi"}}});
  run_sync(run_test(llm, {.frames_to_send = {declared, std::make_shared<LLMContextFrame>(context),
                                              std::make_shared<SleepFrame>(0.1)}}));
  BOOST_REQUIRE(llm->seen_instruction);
  BOOST_TEST(llm->seen_instruction->find("- tone: calm.") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(the_reading_leads_the_users_message_when_expressive) {
  std::optional<UserTurnStoppedMessage> stopped;
  auto context = converse(true, {tone({{"worried", 0.8}})}, &stopped);
  BOOST_TEST(first_content(context) == "([tone worried=0.80]) I am late");
  BOOST_REQUIRE(stopped);
  BOOST_REQUIRE(stopped->perception);
  BOOST_TEST(stopped->perception->at(0).labels.at(0).first == "worried");
}

BOOST_AUTO_TEST_CASE(the_reading_is_ignored_unless_expressive) {
  BOOST_TEST(first_content(converse(false, {tone({{"worried", 0.8}})})) == "I am late");
}

BOOST_AUTO_TEST_CASE(speakers_are_numbered_in_the_order_they_first_appear) {
  DiarizingSTT stt;
  BOOST_TEST(!stt.speaker_for(std::nullopt));
  auto b = stt.speaker_for("B");
  auto a = stt.speaker_for("A");
  BOOST_TEST(b->number == 1);
  BOOST_TEST(a->number == 2);
  BOOST_CHECK(*stt.speaker_for("B") == *b);
}

BOOST_AUTO_TEST_SUITE_END()
