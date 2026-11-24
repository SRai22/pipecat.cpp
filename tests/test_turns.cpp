#include <boost/test/unit_test.hpp>

#include <cmath>
#include <numbers>

#include "pipecat/audio/turn/smart_turn.hpp"
#include "pipecat/audio/utils.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string sine_pcm(int rate, double freq, double secs, double amp = 0.5) {
  std::vector<float> s(static_cast<size_t>(rate * secs));
  for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<float>(amp * std::sin(2 * std::numbers::pi * freq * i / rate));
  return float_to_pcm16(s);
}

/// Answers Complete or Incomplete without a model.
class MockTurnAnalyzer : public BaseTurnAnalyzer {
 public:
  explicit MockTurnAnalyzer(EndOfTurnState verdict) : verdict_(verdict) {}
  bool speech_triggered() const override { return false; }
  EndOfTurnState append_audio(std::string_view, bool) override { return EndOfTurnState::Incomplete; }
  Awaitable<std::pair<EndOfTurnState, MetricsDataPtr>> analyze_end_of_turn() override {
    ++analyses;
    co_return std::make_pair(verdict_, MetricsDataPtr{});
  }
  void clear() override { ++clears; }
  int analyses = 0, clears = 0;

 private:
  EndOfTurnState verdict_;
};

/// Sends a user turn (VAD start, audio, final transcript, VAD stop) to an aggregator running
/// the analyzer stop strategy; returns the frames it pushed and the context.
struct TurnRun {
  RunTestResult result;
  LLMContextPtr context;
  std::shared_ptr<MockTurnAnalyzer> analyzer;
  bool inferred = false;
};

TurnRun run_turn(EndOfTurnState verdict, double wait_secs, bool finalized_frame = false) {
  TurnRun run;
  run.analyzer = std::make_shared<MockTurnAnalyzer>(verdict);
  run.context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.user_turn_strategies.start = {std::make_shared<VADUserTurnStartStrategy>()};
  params.user_turn_strategies.stop = {std::make_shared<TurnAnalyzerUserTurnStopStrategy>(run.analyzer)};
  auto user = std::make_shared<LLMUserAggregator>(run.context, params);
  // The aggregator also flushes at the end of the session, so only the event tells a real decision.
  user->add_event_handler("on_user_turn_inference_triggered", [&run]() { run.inferred = true; });
  auto t = std::make_shared<TranscriptionFrame>("Hello world", "user", time_now_iso8601());
  // The confirmation arrives on the transcript, or as a frame of its own after it.
  t->finalized = !finalized_frame;
  std::vector<FramePtr> frames{std::make_shared<VADUserStartedSpeakingFrame>(0.2), t};
  if (finalized_frame) frames.push_back(std::make_shared<TranscriptionFinalizedFrame>());
  frames.push_back(std::make_shared<VADUserStoppedSpeakingFrame>(0.2));
  frames.push_back(std::make_shared<SleepFrame>(wait_secs));
  run.result = run_sync(run_test(user, {.frames_to_send = std::move(frames)}));
  return run;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(smart_turn_strategy)

BOOST_AUTO_TEST_CASE(complete_verdict_ends_turn_without_speech_timeout) {
  // Far less than SpeechTimeout's 0.6 s: the analyzer and the finalized transcript decide.
  auto run = run_turn(EndOfTurnState::Complete, 0.3);
  BOOST_TEST(run.inferred);
  BOOST_TEST(run.analyzer->analyses == 1);
  BOOST_REQUIRE_EQUAL(run.context->messages().size(), 1u);
  BOOST_TEST(run.context->messages()[0].as_object().at("content").as_string() == "Hello world");
}

BOOST_AUTO_TEST_CASE(finalized_frame_confirms_the_transcript) {
  auto run = run_turn(EndOfTurnState::Complete, 0.3, true);
  BOOST_TEST(run.inferred);
  BOOST_REQUIRE_EQUAL(run.context->messages().size(), 1u);
}

BOOST_AUTO_TEST_CASE(incomplete_verdict_holds_the_turn_open) {
  auto run = run_turn(EndOfTurnState::Incomplete, 0.3);
  BOOST_TEST(!run.inferred);
  BOOST_TEST(run.analyzer->analyses == 1);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(smart_turn_buffer)

class FixedPredictor : public BaseSmartTurn {
 public:
  FixedPredictor(bool complete, SmartTurnParams params) : BaseSmartTurn(16000, params), complete_(complete) {
    set_sample_rate(16000);
  }
  size_t last_size = 0;

 protected:
  SmartTurnPrediction predict_endpoint(const std::vector<float>& audio) override {
    last_size = audio.size();
    return {complete_, complete_ ? 0.9 : 0.1};
  }

 private:
  bool complete_;
};

BOOST_AUTO_TEST_CASE(prediction_follows_the_model_and_clears_when_complete) {
  FixedPredictor analyzer(true, {});
  auto chunk = sine_pcm(16000, 440, 0.02);
  for (int i = 0; i < 10; ++i) analyzer.append_audio(chunk, true);
  BOOST_TEST(analyzer.speech_triggered());
  auto [state, metrics] = run_sync(analyzer.analyze_end_of_turn());
  BOOST_TEST((state == EndOfTurnState::Complete));
  BOOST_REQUIRE(metrics);
  BOOST_TEST(static_cast<TurnMetricsData&>(*metrics).probability == 0.9);
  BOOST_TEST(analyzer.last_size == 10u * 320u);
  BOOST_TEST(!analyzer.speech_triggered());
}

BOOST_AUTO_TEST_CASE(incomplete_keeps_speech_triggered_and_silence_times_out) {
  FixedPredictor analyzer(false, {.stop_secs = 0.1});
  auto chunk = sine_pcm(16000, 440, 0.02);
  auto silence = std::string(640, '\0');
  analyzer.append_audio(chunk, true);
  auto [state, metrics] = run_sync(analyzer.analyze_end_of_turn());
  BOOST_TEST((state == EndOfTurnState::Incomplete));
  BOOST_TEST(analyzer.speech_triggered());
  EndOfTurnState last = EndOfTurnState::Incomplete;
  for (int i = 0; i < 10 && last == EndOfTurnState::Incomplete; ++i) last = analyzer.append_audio(silence, false);
  BOOST_TEST((last == EndOfTurnState::Complete));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(whisper_features)

BOOST_AUTO_TEST_CASE(a_tone_lands_in_its_mel_bin) {
  std::vector<float> audio(16000 * 8);
  for (size_t i = 0; i < audio.size(); ++i) audio[i] = 0.5f * std::sin(2 * std::numbers::pi * 1000.0 * i / 16000);
  auto f = compute_whisper_log_mel_features(audio);
  BOOST_REQUIRE_EQUAL(f.size(), 80u * 800u);
  // 1 kHz is mel 15 of 45.25 on the Slaney scale: bin ~26.8 of 80.
  int best = 0;
  double best_energy = -1e9;
  for (int m = 0; m < 80; ++m) {
    double e = 0;
    for (int t = 100; t < 700; ++t) e += f[m * 800 + t];
    if (e > best_energy) best_energy = e, best = m;
  }
  BOOST_TEST(best >= 25);
  BOOST_TEST(best <= 28);
  for (float v : f) BOOST_REQUIRE(v >= -1.0f && v <= 2.0f);
}

BOOST_AUTO_TEST_SUITE_END()

#ifdef PIPECAT_WITH_ONNXRUNTIME
BOOST_AUTO_TEST_SUITE(smart_turn_model)

BOOST_AUTO_TEST_CASE(model_runs_and_returns_a_probability) {
  LocalSmartTurnAnalyzerV3 analyzer;
  analyzer.set_sample_rate(16000);
  auto chunk = sine_pcm(16000, 220, 0.02);
  for (int i = 0; i < 100; ++i) analyzer.append_audio(chunk, true);
  auto [state, metrics] = run_sync(analyzer.analyze_end_of_turn());
  BOOST_REQUIRE(metrics);
  auto& m = static_cast<TurnMetricsData&>(*metrics);
  BOOST_TEST(m.probability >= 0.0);
  BOOST_TEST(m.probability <= 1.0);
  BOOST_TEST_MESSAGE("smart turn probability for a steady tone: " << m.probability);
}

BOOST_AUTO_TEST_SUITE_END()
#endif

BOOST_AUTO_TEST_SUITE(user_mute)

BOOST_AUTO_TEST_CASE(strategies_follow_bot_and_function_call_frames) {
  AlwaysUserMuteStrategy always;
  FirstSpeechUserMuteStrategy first;
  MuteUntilFirstBotCompleteUserMuteStrategy until_first;
  FunctionCallUserMuteStrategy calls;
  auto step = [](BaseUserMuteStrategy& s, FramePtr f) { return run_sync(s.process_frame(std::move(f))); };

  BOOST_TEST(!step(always, std::make_shared<StartFrame>()));
  BOOST_TEST(step(always, std::make_shared<BotStartedSpeakingFrame>()));
  BOOST_TEST(!step(always, std::make_shared<BotStoppedSpeakingFrame>()));

  BOOST_TEST(!step(first, std::make_shared<StartFrame>()));
  BOOST_TEST(step(first, std::make_shared<BotStartedSpeakingFrame>()));
  BOOST_TEST(!step(first, std::make_shared<BotStoppedSpeakingFrame>()));
  BOOST_TEST(!step(first, std::make_shared<BotStartedSpeakingFrame>()));  // Later speech isn't muted.

  BOOST_TEST(step(until_first, std::make_shared<StartFrame>()));  // Muted from the start.
  BOOST_TEST(step(until_first, std::make_shared<BotStartedSpeakingFrame>()));
  BOOST_TEST(!step(until_first, std::make_shared<BotStoppedSpeakingFrame>()));

  auto started = std::make_shared<FunctionCallsStartedFrame>();
  started->function_calls = {{"f", "call_1", json::object{}, nullptr}};
  BOOST_TEST(step(calls, started));
  auto result = std::make_shared<FunctionCallResultFrame>();
  result->tool_call_id = "call_1";
  BOOST_TEST(!step(calls, result));
}

BOOST_AUTO_TEST_CASE(failed_first_speech_releases_the_mute) {
  MuteUntilFirstBotCompleteUserMuteStrategy s;
  BOOST_TEST(run_sync(s.process_frame(std::make_shared<StartFrame>())));
  BOOST_TEST(!run_sync(s.process_frame(std::make_shared<ErrorFrame>("tts failed"))));
}

BOOST_AUTO_TEST_CASE(aggregator_drops_user_frames_while_muted) {
  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.user_mute_strategies = {std::make_shared<AlwaysUserMuteStrategy>()};
  auto user = std::make_shared<LLMUserAggregator>(context, params);
  int muted = 0, unmuted = 0;
  user->add_event_handler("on_user_mute_started", [&]() { ++muted; });
  user->add_event_handler("on_user_mute_stopped", [&]() { ++unmuted; });
  auto t = std::make_shared<TranscriptionFrame>("Hello", "user", time_now_iso8601());
  auto result = run_sync(run_test(user, {.frames_to_send = {std::make_shared<BotStartedSpeakingFrame>(),
                                                            std::make_shared<SleepFrame>(0.05),
                                                            std::make_shared<VADUserStartedSpeakingFrame>(0.2), t,
                                                            std::make_shared<SleepFrame>(0.1),
                                                            std::make_shared<BotStoppedSpeakingFrame>(),
                                                            std::make_shared<SleepFrame>(0.05)}}));
  bool user_started = false, mute_frame = false;
  for (auto& f : result.down) {
    user_started |= is<UserStartedSpeakingFrame>(f);
    mute_frame |= is<UserMuteStartedFrame>(f);
  }
  BOOST_TEST(!user_started);
  BOOST_TEST(mute_frame);
  BOOST_TEST(muted == 1);
  BOOST_TEST(unmuted == 1);
}

BOOST_AUTO_TEST_SUITE_END()

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/turns/speculation_gate.hpp"

namespace {

/// Answers "Answer: <last user message>" after a short delay, and records what it was asked.
class EchoLLMService : public LLMService {
 public:
  EchoLLMService()
      : LLMService(json::object{{"model", "echo"}}, {}, std::make_unique<OpenAILLMAdapter>(), "EchoLLMService") {}
  std::vector<std::string> asked;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    auto text = std::string(context->messages().back().as_object().at("content").as_string());
    asked.push_back(text);
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    co_await sleep(Seconds(0.02));
    co_await push_llm_text("Answer: " + text);
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }
};

struct EagerRun {
  RunTestResult result;
  std::shared_ptr<EchoLLMService> llm;
  LLMContextPtr context;
  std::vector<std::string> bot_text;       // LLMTextFrames, in order.
  int user_stopped_at = -1, first_text_at = -1;
};

/// Runs an eager end of turn: `eager` predicted, then `committed` arrives and the turn stops.
/// `withdraw` has the service withdraw the prediction instead of committing.
EagerRun run_eager(const std::string& eager, const std::string& committed, bool withdraw = false) {
  EagerRun run;
  run.llm = std::make_shared<EchoLLMService>();
  run.context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams params;
  params.user_turn_strategies = eager_user_turn_strategies();
  auto user = std::make_shared<LLMUserAggregator>(run.context, params);
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{user, run.llm});
  auto eager_frame = std::make_shared<EagerTranscriptionFrame>();
  eager_frame->text = eager;
  std::vector<FramePtr> frames{std::make_shared<ProposedUserStartedSpeakingFrame>(), std::make_shared<SleepFrame>(0.05),
                               eager_frame, std::make_shared<SleepFrame>(0.15)};
  if (withdraw) {
    frames.push_back(std::make_shared<UserTurnResponseCancelFrame>());
    frames.push_back(std::make_shared<SleepFrame>(0.1));
  } else {
    frames.push_back(std::make_shared<TranscriptionFrame>(committed, "user", time_now_iso8601()));
    frames.push_back(std::make_shared<SleepFrame>(0.05));
    frames.push_back(std::make_shared<ProposedUserStoppedSpeakingFrame>());
    frames.push_back(std::make_shared<SleepFrame>(0.8));
  }
  run.result = run_sync(run_test(pipeline, {.frames_to_send = frames}));
  for (size_t i = 0; i < run.result.down.size(); ++i) {
    auto& f = run.result.down[i];
    if (is<UserStoppedSpeakingFrame>(f)) run.user_stopped_at = static_cast<int>(i);
    if (auto* t = frame_cast<LLMTextFrame>(f)) {
      run.bot_text.push_back(t->text);
      if (run.first_text_at < 0) run.first_text_at = static_cast<int>(i);
    }
  }
  return run;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(eager_end_of_turn)

BOOST_AUTO_TEST_CASE(matching_commit_keeps_the_speculative_response) {
  auto run = run_eager("hello there", "Hello there.");
  // One inference, on the eager transcript, released only once the turn ended.
  BOOST_REQUIRE_EQUAL(run.llm->asked.size(), 1u);
  BOOST_TEST(run.llm->asked[0] == "hello there");
  BOOST_REQUIRE_EQUAL(run.bot_text.size(), 1u);
  BOOST_TEST(run.bot_text[0] == "Answer: hello there");
  BOOST_REQUIRE(run.user_stopped_at >= 0);
  BOOST_TEST(run.first_text_at > run.user_stopped_at);
  // The context records the committed transcript, not the eager one.
  BOOST_REQUIRE_EQUAL(run.context->messages().size(), 1u);
  BOOST_TEST(run.context->messages()[0].as_object().at("content").as_string() == "Hello there.");
}

BOOST_AUTO_TEST_CASE(different_commit_discards_it_and_answers_the_committed_transcript) {
  auto run = run_eager("hello there", "Hello there, how are you?");
  BOOST_REQUIRE_EQUAL(run.llm->asked.size(), 2u);
  BOOST_TEST(run.llm->asked[1] == "Hello there, how are you?");
  // Only the answer to what the user actually said is heard.
  BOOST_REQUIRE_EQUAL(run.bot_text.size(), 1u);
  BOOST_TEST(run.bot_text[0] == "Answer: Hello there, how are you?");
}

BOOST_AUTO_TEST_CASE(withdrawn_prediction_never_reaches_the_user) {
  auto run = run_eager("hello there", "", true);
  BOOST_TEST(run.llm->asked.size() == 1u);
  BOOST_TEST(run.bot_text.empty());
  BOOST_TEST(run.context->messages().empty());
}

BOOST_AUTO_TEST_CASE(normalized_match_ignores_case_punctuation_and_apostrophes) {
  NormalizedMatch match;
  BOOST_TEST(match.matches("it's me", "Its me!"));
  BOOST_TEST(match.matches("hello   there", "Hello, there."));
  BOOST_TEST(!match.matches("hello there", "hello there friend"));
  BOOST_TEST(!ExactMatch().matches("hello there", "Hello there."));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(speculation_gate)

BOOST_AUTO_TEST_CASE(holds_until_turn_end_then_releases_in_order) {
  SpeculationGate gate;
  gate.begin_speculation(true);
  auto down = FrameDirection::Downstream;
  BOOST_TEST(gate.process(std::make_shared<LLMFullResponseStartFrame>(), down).empty());
  BOOST_TEST(gate.process(std::make_shared<LLMTextFrame>("a"), down).empty());
  BOOST_TEST((gate.state() == SpeculationState::Holding));
  auto out = gate.process(std::make_shared<UserStoppedSpeakingFrame>(), down);
  BOOST_REQUIRE_EQUAL(out.size(), 3u);
  BOOST_TEST(is<UserStoppedSpeakingFrame>(out[0].first));  // The release follows the turn end.
  BOOST_TEST(is<LLMFullResponseStartFrame>(out[1].first));
  BOOST_TEST((gate.state() == SpeculationState::Open));
}

BOOST_AUTO_TEST_CASE(a_turn_already_over_is_not_held) {
  SpeculationGate gate;
  gate.process(std::make_shared<UserStoppedSpeakingFrame>(), FrameDirection::Downstream);
  gate.begin_speculation(true);  // The confirmation overtook the inference.
  BOOST_TEST(!gate.is_speculating());
  BOOST_TEST(gate.process(std::make_shared<LLMFullResponseStartFrame>(), FrameDirection::Downstream).size() == 1u);
}

BOOST_AUTO_TEST_CASE(cancel_drops_the_response_and_its_tail) {
  SpeculationGate gate;
  auto down = FrameDirection::Downstream;
  gate.begin_speculation(true);
  gate.process(std::make_shared<LLMFullResponseStartFrame>(), down);
  gate.process(std::make_shared<LLMTextFrame>("a"), down);
  auto out = gate.process(std::make_shared<UserTurnResponseCancelFrame>(), down);
  BOOST_TEST(out.size() == 1u);  // Just the cancel frame itself.
  BOOST_TEST((gate.state() == SpeculationState::Dropping));
  BOOST_TEST(gate.process(std::make_shared<LLMTextFrame>("late"), down).empty());
  BOOST_TEST(gate.process(std::make_shared<LLMFullResponseEndFrame>(), down).empty());
  BOOST_TEST((gate.state() == SpeculationState::Open));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(empty_user_turn)

namespace {

struct EmptyTurnRun {
  LLMContextPtr context = std::make_shared<LLMContext>();
  RunTestResult result;
  int developer_messages() const {
    int n = 0;
    for (auto& m : context->messages()) n += m.as_object().at("role").as_string() == "developer";
    return n;
  }
  int context_frames() const {
    int n = 0;
    for (auto& f : result.down) n += is<LLMContextFrame>(f);
    return n;
  }
};

/// Runs `turns` empty user turns (VAD speech with no transcript), after `before` frames.
EmptyTurnRun run_empty_turns(int turns, std::vector<FramePtr> before = {}, EmptyUserTurnConfig config = {}) {
  EmptyTurnRun run;
  LLMUserAggregatorParams params;
  params.user_turn_strategies.start = {std::make_shared<VADUserTurnStartStrategy>()};
  params.user_turn_strategies.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(0.1, false)};
  params.empty_user_turn = config;
  auto user = std::make_shared<LLMUserAggregator>(run.context, params);
  std::vector<FramePtr> frames = std::move(before);
  for (int i = 0; i < turns; ++i) {
    frames.push_back(std::make_shared<VADUserStartedSpeakingFrame>(0.2));
    frames.push_back(std::make_shared<SleepFrame>(0.05));
    frames.push_back(std::make_shared<VADUserStoppedSpeakingFrame>(0.2));
    frames.push_back(std::make_shared<SleepFrame>(0.4));
  }
  run.result = run_sync(run_test(user, {.frames_to_send = frames}));
  return run;
}

}  // namespace

BOOST_AUTO_TEST_CASE(empty_turn_that_interrupts_the_bot_asks_the_user_to_repeat) {
  auto run = run_empty_turns(1);
  BOOST_TEST(run.developer_messages() == 1);
  BOOST_TEST(run.context_frames() == 1);
}

BOOST_AUTO_TEST_CASE(empty_turn_while_the_bot_is_idle_is_left_unanswered) {
  auto run = run_empty_turns(1, {std::make_shared<BotStoppedSpeakingFrame>(), std::make_shared<SleepFrame>(0.05)});
  BOOST_TEST(run.developer_messages() == 0);
  BOOST_TEST(run.context_frames() == 0);
}

BOOST_AUTO_TEST_CASE(idle_prompt_answers_an_idle_empty_turn) {
  EmptyUserTurnConfig config;
  config.idle_prompt = "Ask if they are still there.";
  auto run = run_empty_turns(1, {std::make_shared<BotStoppedSpeakingFrame>(), std::make_shared<SleepFrame>(0.05)}, config);
  BOOST_TEST(run.developer_messages() == 1);
}

BOOST_AUTO_TEST_CASE(only_the_configured_number_of_empty_turns_in_a_row_is_answered) {
  auto run = run_empty_turns(3);
  BOOST_TEST(run.developer_messages() == 1);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(user_idle)

namespace {
// Runs the user aggregator with both timers at 0.1 s over `frames` and counts the idle and waiting reports.
std::pair<int, int> idle_reports(std::vector<FramePtr> frames) {
  LLMUserAggregatorParams params;
  params.user_idle_timeout = 0.1;
  params.user_waiting_timeout = 0.1;
  auto user = std::make_shared<LLMUserAggregator>(std::make_shared<LLMContext>(), params);
  frames.push_back(std::make_shared<SleepFrame>(0.4));
  auto result = run_sync(run_test(user, {.frames_to_send = std::move(frames)}));
  int idle = 0, waiting = 0;
  for (auto& f : result.down) {
    idle += is<UserTurnIdleFrame>(f);
    waiting += is<UserWaitingFrame>(f);
  }
  return {idle, waiting};
}

FramePtr background_work(bool started, const std::string& id) {
  if (started) {
    auto f = std::make_shared<BackgroundWorkStartedFrame>();
    f->work_id = id;
    return f;
  }
  auto f = std::make_shared<BackgroundWorkFinishedFrame>();
  f->work_id = id;
  return f;
}
}  // namespace

BOOST_AUTO_TEST_CASE(quiet_user_is_idle) {
  auto [idle, waiting] = idle_reports({std::make_shared<BotStoppedSpeakingFrame>()});
  BOOST_TEST(idle == 1);
  BOOST_TEST(waiting == 0);
}

BOOST_AUTO_TEST_CASE(user_is_waiting_while_background_work_runs) {
  auto [idle, waiting] = idle_reports({std::make_shared<BotStoppedSpeakingFrame>(), background_work(true, "a")});
  BOOST_TEST(idle == 0);
  BOOST_TEST(waiting == 1);
}

BOOST_AUTO_TEST_CASE(finished_background_work_hands_over_to_idle) {
  auto [idle, waiting] = idle_reports(
      {std::make_shared<BotStoppedSpeakingFrame>(), background_work(true, "a"), background_work(false, "a")});
  BOOST_TEST(idle == 1);
  BOOST_TEST(waiting == 0);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(spoken_words)

BOOST_AUTO_TEST_CASE(counts_whitespace_separated_words) {
  BOOST_TEST(count_spoken_words("") == 0);
  BOOST_TEST(count_spoken_words("hello  big world") == 3);
}

BOOST_AUTO_TEST_CASE(each_chinese_or_japanese_letter_is_a_word) {
  BOOST_TEST(count_spoken_words("你好吗") == 3);
  BOOST_TEST(count_spoken_words("你好，世界。") == 4);        // punctuation is not a word
  BOOST_TEST(count_spoken_words("こんにちは") == 5);
  BOOST_TEST(count_spoken_words("我 love 你") == 3);           // a Latin run in the same token is one word
  BOOST_TEST(count_spoken_words("안녕하세요") == 1);           // Korean is space-separated
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(content_filter_errors)

BOOST_AUTO_TEST_CASE(content_filter_400_is_not_permanent) {
  auto filtered = std::make_exception_ptr(HttpError(400, "HTTP 400", R"({"error":{"code":"content_filter"}})"));
  BOOST_TEST((classify_http_exception(filtered) == ErrorCategory::ContentFiltered));
  BOOST_TEST(!is_permanent(ErrorCategory::ContentFiltered));
  auto plain = std::make_exception_ptr(HttpError(400, "HTTP 400", R"({"error":{"code":"invalid_value"}})"));
  BOOST_TEST((classify_http_exception(plain) == ErrorCategory::InvalidRequest));
}

BOOST_AUTO_TEST_SUITE_END()
