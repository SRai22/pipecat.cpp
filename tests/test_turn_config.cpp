#include <boost/test/unit_test.hpp>

#include <memory>
#include <optional>
#include <vector>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Answers Complete or Incomplete without a model.
class FixedVerdictAnalyzer : public BaseTurnAnalyzer {
 public:
  explicit FixedVerdictAnalyzer(EndOfTurnState verdict) : verdict_(verdict) {}
  bool speech_triggered() const override { return false; }
  EndOfTurnState append_audio(std::string_view, bool) override { return EndOfTurnState::Incomplete; }
  Awaitable<std::pair<EndOfTurnState, MetricsDataPtr>> analyze_end_of_turn() override {
    co_return std::make_pair(verdict_, MetricsDataPtr{});
  }
  void clear() override {}

 private:
  EndOfTurnState verdict_;
};

struct Outcome {
  bool inferred = false;
  int inferences = 0;
  int stops = 0;
  int user_messages = 0;
  int developer_messages = 0;
  int context_frames = 0;
};

Outcome run_aggregator(UserTurnStrategies strategies, std::vector<FramePtr> frames,
                       std::optional<EmptyUserTurnConfig> empty_turn = EmptyUserTurnConfig{}) {
  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.user_turn_strategies = std::move(strategies);
  params.empty_user_turn = empty_turn;
  auto user = std::make_shared<LLMUserAggregator>(context, params);
  Outcome out;
  // The aggregator also flushes at the end of the session, so only the event tells a real decision.
  user->add_event_handler("on_user_turn_inference_triggered", [&out]() {
    out.inferred = true;
    ++out.inferences;
  });
  user->add_event_handler("on_user_turn_stopped", [&out](UserTurnStoppedMessage) { ++out.stops; });
  auto result = run_sync(run_test(user, {.frames_to_send = std::move(frames)}));
  for (auto& m : context->messages()) {
    auto role = m.as_object().at("role").as_string();
    out.user_messages += role == "user";
    out.developer_messages += role == "developer";
  }
  for (auto& f : result.down) out.context_frames += is<LLMContextFrame>(f);
  return out;
}

FramePtr started() { return std::make_shared<VADUserStartedSpeakingFrame>(0.2); }
FramePtr stopped() { return std::make_shared<VADUserStoppedSpeakingFrame>(0.2); }
FramePtr sleep_for(double secs) { return std::make_shared<SleepFrame>(secs); }
FramePtr transcript(bool finalized) {
  auto t = std::make_shared<TranscriptionFrame>("Hello world", "user", time_now_iso8601());
  t->finalized = finalized;
  return t;
}
FramePtr stt_latency(double p99) {
  auto m = std::make_shared<STTMetadataFrame>();
  m->service_name = "stt";
  m->ttfs_p99_latency = p99;
  return m;
}

/// [analyzer verdict, silence timer] stop strategies.
UserTurnStrategies analyzer_and_silence(EndOfTurnState verdict, double silence_secs, StrategyMode mode) {
  UserTurnStrategies s;
  s.start = {std::make_shared<VADUserTurnStartStrategy>()};
  s.stop = {std::make_shared<TurnAnalyzerUserTurnStopStrategy>(std::make_shared<FixedVerdictAnalyzer>(verdict)),
            std::make_shared<SpeechTimeoutUserTurnStopStrategy>(silence_secs)};
  s.stop_mode = mode;
  return s;
}

UserTurnStrategies speech_timeout_only(double silence_secs) {
  UserTurnStrategies s;
  s.start = {std::make_shared<VADUserTurnStartStrategy>()};
  s.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(silence_secs)};
  return s;
}

std::vector<FramePtr> one_turn(bool finalized, double wait_secs, std::optional<double> stt_p99 = std::nullopt) {
  std::vector<FramePtr> frames;
  if (stt_p99) frames.push_back(stt_latency(*stt_p99));
  frames.push_back(started());
  frames.push_back(transcript(finalized));
  frames.push_back(stopped());
  frames.push_back(sleep_for(wait_secs));
  return frames;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(turn_config)

#ifdef PIPECAT_WITH_ONNXRUNTIME
BOOST_AUTO_TEST_CASE(the_default_stop_strategies_are_one_smart_turn_strategy) {
  auto stop = default_user_turn_stop_strategies();
  BOOST_REQUIRE_EQUAL(stop.size(), 1u);
  BOOST_TEST((dynamic_cast<TurnAnalyzerUserTurnStopStrategy*>(stop[0].get()) != nullptr));
}
#endif

BOOST_AUTO_TEST_CASE(the_default_start_strategies_are_vad_then_transcription_and_the_library_stop_default_is_unchanged) {
  auto start = default_user_turn_start_strategies();
  BOOST_REQUIRE_EQUAL(start.size(), 2u);
  BOOST_TEST((dynamic_cast<VADUserTurnStartStrategy*>(start[0].get()) != nullptr));
  BOOST_TEST((dynamic_cast<TranscriptionUserTurnStartStrategy*>(start[1].get()) != nullptr));
  // The library default for an empty stop list is unchanged.
  UserTurnStrategies empty;
  empty.apply_defaults();
  BOOST_REQUIRE_EQUAL(empty.stop.size(), 1u);
  BOOST_TEST((dynamic_cast<SpeechTimeoutUserTurnStopStrategy*>(empty.stop[0].get()) != nullptr));
}

BOOST_AUTO_TEST_CASE(first_mode_ends_the_turn_on_the_silence_timer_when_the_analyzer_keeps_waiting) {
  auto outcome = run_aggregator(analyzer_and_silence(EndOfTurnState::Incomplete, 0.3, StrategyMode::First),
                                one_turn(true, 1.0));
  BOOST_TEST(outcome.inferred);
  BOOST_TEST(outcome.user_messages == 1);
}

BOOST_AUTO_TEST_CASE(first_mode_ends_the_turn_on_the_analyzer_before_the_silence_timer) {
  auto outcome = run_aggregator(analyzer_and_silence(EndOfTurnState::Complete, 5.0, StrategyMode::First),
                                one_turn(true, 0.4));
  BOOST_TEST(outcome.inferred);
  BOOST_TEST(outcome.user_messages == 1);
}

BOOST_AUTO_TEST_CASE(first_mode_ends_the_turn_once_even_when_the_other_timer_would_fire_later) {
  // The analyzer decides at once; the 0.3 s silence timer must not end a second turn afterwards.
  auto outcome = run_aggregator(analyzer_and_silence(EndOfTurnState::Complete, 0.3, StrategyMode::First),
                                one_turn(true, 1.0));
  BOOST_TEST(outcome.stops == 1);
  BOOST_TEST(outcome.inferences == 1);
  BOOST_TEST(outcome.user_messages == 1);
}

BOOST_AUTO_TEST_CASE(a_second_turn_after_the_first_is_not_affected_by_stale_state) {
  auto frames = one_turn(true, 0.5);
  for (auto& f : one_turn(true, 0.5)) frames.push_back(f);
  auto outcome = run_aggregator(speech_timeout_only(0.1), std::move(frames));
  BOOST_TEST(outcome.stops == 2);
  BOOST_TEST(outcome.user_messages == 2);
}

BOOST_AUTO_TEST_CASE(speaking_again_before_the_silence_timer_fires_keeps_one_turn) {
  std::vector<FramePtr> frames{started(), transcript(true), stopped(), sleep_for(0.2), started(), sleep_for(0.7),
                               transcript(true), stopped(), sleep_for(1.0)};
  auto outcome = run_aggregator(speech_timeout_only(0.5), std::move(frames));
  BOOST_TEST(outcome.stops == 1);
  BOOST_TEST(outcome.user_messages == 1);  // the two utterances are one turn
}

BOOST_AUTO_TEST_CASE(a_finalized_transcript_arriving_during_the_stt_wait_ends_the_turn_at_once) {
  // The transcript comes 0.2 s after the stop, well inside the 1.3 s STT wait it cancels.
  std::vector<FramePtr> frames{stt_latency(1.5), started(), stopped(), sleep_for(0.2), transcript(true), sleep_for(0.5)};
  auto outcome = run_aggregator(speech_timeout_only(0.1), std::move(frames));
  BOOST_TEST(outcome.inferred);
  BOOST_TEST(outcome.user_messages == 1);
}

BOOST_AUTO_TEST_CASE(all_mode_waits_for_the_analyzer_even_after_the_silence_timer) {
  // The library default: with an analyzer that never says complete, the turn does not end.
  auto outcome = run_aggregator(analyzer_and_silence(EndOfTurnState::Incomplete, 0.3, StrategyMode::All),
                                one_turn(true, 1.0));
  BOOST_TEST(!outcome.inferred);
}

BOOST_AUTO_TEST_CASE(a_finalized_transcript_skips_the_stt_latency_wait) {
  // STT p99 1.5 s minus the VAD stop 0.2 s would hold the turn for 1.3 s; finalization short-circuits it.
  auto outcome = run_aggregator(speech_timeout_only(0.1), one_turn(true, 0.5, 1.5));
  BOOST_TEST(outcome.inferred);
  BOOST_TEST(outcome.user_messages == 1);
}

BOOST_AUTO_TEST_CASE(an_unfinalized_transcript_waits_out_the_stt_latency) {
  auto early = run_aggregator(speech_timeout_only(0.1), one_turn(false, 0.5, 1.5));
  BOOST_TEST(!early.inferred);
  auto late = run_aggregator(speech_timeout_only(0.1), one_turn(false, 2.0, 1.5));
  BOOST_TEST(late.inferred);
  BOOST_TEST(late.user_messages == 1);
}

BOOST_AUTO_TEST_CASE(a_turn_without_a_transcript_does_not_end_while_the_transcript_is_required) {
  std::vector<FramePtr> frames{started(), stopped(), sleep_for(0.6)};
  auto outcome = run_aggregator(speech_timeout_only(0.1), std::move(frames), std::nullopt);
  BOOST_TEST(!outcome.inferred);
}

BOOST_AUTO_TEST_CASE(empty_turn_recovery_can_be_switched_off) {
  UserTurnStrategies strategies;
  strategies.start = {std::make_shared<VADUserTurnStartStrategy>()};
  strategies.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(0.1, false)};
  auto empty_turn_frames = [] {
    return std::vector<FramePtr>{started(), sleep_for(0.05), stopped(), sleep_for(0.4)};
  };
  // With the default config an empty turn that interrupts the bot asks the user to repeat.
  auto with_recovery = run_aggregator(strategies, empty_turn_frames());
  BOOST_TEST(with_recovery.developer_messages == 1);
  BOOST_TEST(with_recovery.context_frames == 1);
  // Without it, nothing reaches the LLM.
  auto without = run_aggregator(strategies, empty_turn_frames(), std::nullopt);
  BOOST_TEST(without.developer_messages == 0);
  BOOST_TEST(without.context_frames == 0);
}

BOOST_AUTO_TEST_SUITE_END()
