#include <boost/test/unit_test.hpp>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;

namespace {

struct FakeDetector : BaseBackchannelDetector {
  explicit FakeDetector(BackchannelPrediction p) : prediction(p) {}
  BackchannelPrediction predict(const std::vector<float>& chunk,
                                const std::array<BackchannelBotState, 2>& bot) override {
    samples = chunk.size();
    bot_speaking = bot[1].speaking;
    ++calls;
    return calls > floor_after ? BackchannelPrediction{0.05f, 0.9f, 0.9f} : prediction;
  }
  BackchannelPrediction prediction;
  size_t samples = 0;
  int calls = 0;
  int floor_after = 1000000;
  bool bot_speaking = false;
};

struct Run {
  std::shared_ptr<FakeDetector> detector;
  LLMContextPtr context = std::make_shared<LLMContext>();
  int turns = 0;
  std::vector<std::string> backchannels;
};

FramePtr audio(double secs, int rate = 16000) {
  return std::make_shared<InputAudioRawFrame>(std::string(static_cast<size_t>(secs * rate) * 2, '\0'), rate, 1);
}

FramePtr transcript(const char* text) {
  return std::make_shared<TranscriptionFrame>(text, "u1", "t0");
}

/// The user says `speech_secs` of something over the bot (or into silence), then it is transcribed.
Run run(BackchannelPrediction prediction, bool bot_talks = true, double speech_secs = 0.4,
        bool transcript_first = false, int rate = 16000, int floor_after = 1000000) {
  Run r;
  r.detector = std::make_shared<FakeDetector>(prediction);
  r.detector->floor_after = floor_after;
  LLMUserAggregatorParams params;
  params.user_turn_strategies.start = {std::make_shared<BackchannelUserTurnStartStrategy>(r.detector)};
  auto user = std::make_shared<LLMUserAggregator>(r.context, params);
  user->add_event_handler("on_user_turn_started", [&r]() { ++r.turns; });
  user->add_event_handler("on_user_backchannel",
                          [&r](UserBackchannelMessage m) { r.backchannels.push_back(m.content); });
  std::vector<FramePtr> frames;
  if (bot_talks) frames.push_back(std::make_shared<BotStartedSpeakingFrame>());
  auto step = [&](FramePtr f) {
    frames.push_back(std::move(f));
    frames.push_back(std::make_shared<SleepFrame>(0.02));
  };
  step(std::make_shared<VADUserStartedSpeakingFrame>(0.2));
  step(audio(speech_secs, rate));
  if (transcript_first) step(transcript("mhm"));
  step(std::make_shared<VADUserStoppedSpeakingFrame>(0.2));
  if (!transcript_first) step(transcript("mhm"));
  run_sync(run_test(user, {.frames_to_send = std::move(frames)}));
  return r;
}

constexpr BackchannelPrediction ACK{0.9f, 0.05f, 0.9f};
constexpr BackchannelPrediction FLOOR{0.05f, 0.9f, 0.9f};
constexpr BackchannelPrediction UNSURE{0.4f, 0.4f, 0.9f};

}  // namespace

BOOST_AUTO_TEST_SUITE(backchannel_strategy)

BOOST_AUTO_TEST_CASE(a_backchannel_over_the_bot_is_reported_and_starts_no_turn) {
  auto r = run(ACK);
  BOOST_TEST(r.turns == 0);
  BOOST_REQUIRE_EQUAL(r.backchannels.size(), 1u);
  BOOST_TEST(r.backchannels[0] == "mhm");
  BOOST_TEST(r.context->messages().empty());
}

BOOST_AUTO_TEST_CASE(a_transcript_ahead_of_the_verdict_is_still_a_backchannel) {
  auto r = run(ACK, true, 0.4, true);
  BOOST_TEST(r.turns == 0);
  BOOST_TEST(r.backchannels.size() == 1u);
  BOOST_TEST(r.context->messages().empty());
}

BOOST_AUTO_TEST_CASE(a_backchannel_over_before_vad_reports_it_is_still_one) {
  auto detector = std::make_shared<FakeDetector>(ACK);
  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.user_turn_strategies.start = {std::make_shared<BackchannelUserTurnStartStrategy>(detector)};
  auto user = std::make_shared<LLMUserAggregator>(context, params);
  int backchannels = 0;
  user->add_event_handler("on_user_backchannel", [&](UserBackchannelMessage) { ++backchannels; });
  std::vector<FramePtr> frames{std::make_shared<BotStartedSpeakingFrame>(),
                               audio(0.4),
                               std::make_shared<SleepFrame>(0.02),
                               std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                               std::make_shared<VADUserStoppedSpeakingFrame>(0.2),
                               std::make_shared<SleepFrame>(0.02),
                               transcript("mhm")};
  run_sync(run_test(user, {.frames_to_send = std::move(frames)}));
  BOOST_TEST(backchannels == 1);
  BOOST_TEST(context->messages().empty());
}

BOOST_AUTO_TEST_CASE(long_speech_is_judged_by_the_backstop) {
  auto r = run(ACK, true, 2.0);
  BOOST_TEST(r.turns == 0);
  BOOST_TEST(r.backchannels.size() == 1u);
}

BOOST_AUTO_TEST_CASE(taking_the_floor_starts_the_turn) {
  auto r = run(FLOOR);
  BOOST_TEST(r.turns == 1);
  BOOST_TEST(r.backchannels.empty());
  BOOST_TEST(r.context->messages().size() == 1u);
}

BOOST_AUTO_TEST_CASE(the_floor_can_still_be_taken_after_the_backstop) {
  auto r = run(ACK, true, 2.0, false, 16000, 40);  // 1.6 s of "yeah", then "wait"
  BOOST_TEST(r.turns == 1);
  BOOST_TEST(r.backchannels.empty());
  BOOST_TEST(r.context->messages().size() == 1u);
}

BOOST_AUTO_TEST_CASE(speech_within_an_open_turn_is_never_a_backchannel) {
  auto detector = std::make_shared<FakeDetector>(ACK);
  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.user_turn_strategies.start = {std::make_shared<BackchannelUserTurnStartStrategy>(detector)};
  auto user = std::make_shared<LLMUserAggregator>(context, params);
  int backchannels = 0;
  user->add_event_handler("on_user_backchannel", [&](UserBackchannelMessage) { ++backchannels; });
  // The turn opens into silence; the bot then talks while the user goes on.
  std::vector<FramePtr> frames{std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                               std::make_shared<SleepFrame>(0.02),
                               std::make_shared<BotStartedSpeakingFrame>(),
                               std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                               audio(0.4),
                               std::make_shared<SleepFrame>(0.02),
                               std::make_shared<VADUserStoppedSpeakingFrame>(0.2),
                               std::make_shared<SleepFrame>(0.02),
                               transcript("go on")};
  run_sync(run_test(user, {.frames_to_send = std::move(frames)}));
  BOOST_TEST(backchannels == 0);
  BOOST_TEST(context->messages().size() == 1u);
}

BOOST_AUTO_TEST_CASE(unsure_speech_starts_the_turn_at_its_transcript) {
  for (bool first : {false, true}) {
    auto r = run(UNSURE, true, 0.4, first);
    BOOST_TEST(r.turns == 1);
    BOOST_TEST(r.backchannels.empty());
    BOOST_TEST(r.context->messages().size() == 1u);
  }
}

BOOST_AUTO_TEST_CASE(speech_into_silence_is_a_turn_whatever_the_model_says) {
  auto r = run(ACK, false);
  BOOST_TEST(r.turns == 1);
  BOOST_TEST(r.backchannels.empty());
  BOOST_TEST(!r.detector->bot_speaking);
}

BOOST_AUTO_TEST_CASE(audio_reaches_the_model_in_40ms_chunks_at_16khz) {
  auto r = run(ACK, true, 0.4, false, 8000);
  BOOST_TEST(r.detector->samples == 640u);
  BOOST_TEST(r.detector->calls >= 9);  // 0.4 s, less what the resampler holds back
  BOOST_TEST(r.detector->calls <= 10);
  BOOST_TEST(r.detector->bot_speaking);
}

BOOST_AUTO_TEST_SUITE_END()

#ifdef PIPECAT_WITH_ONNXRUNTIME
BOOST_AUTO_TEST_SUITE(backchannel_model)

BOOST_AUTO_TEST_CASE(model_runs_streams_and_resets) {
  BackchannelDetector detector;
  const std::vector<float> silence(640, 0.0f);
  const std::array<BackchannelBotState, 2> bot{};
  auto first = detector.predict(silence, bot);
  BackchannelPrediction last;
  for (int i = 0; i < 25; ++i) last = detector.predict(silence, bot);
  BOOST_TEST(last.floor < 0.5f);
  BOOST_TEST(last.voice < 0.5f);
  BOOST_TEST(last.backchannel >= 0.0f);
  BOOST_TEST(last.backchannel + last.floor <= 1.001f);
  detector.reset();
  BOOST_TEST(detector.predict(silence, bot).floor == first.floor);
  BOOST_CHECK_THROW(detector.predict(std::vector<float>(10), bot), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
#endif
