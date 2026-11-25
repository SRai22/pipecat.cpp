// ErrorObserver and FunctionCallObserver.
#include <boost/test/unit_test.hpp>

#include "pipecat/observers/error_observer.hpp"
#include "pipecat/observers/bot_speech_observer.hpp"
#include "pipecat/observers/function_call_observer.hpp"
#include "pipecat/observers/service_metrics_observer.hpp"
#include "pipecat/observers/speaking_observer.hpp"
#include "pipecat/observers/user_bot_latency_observer.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Passes frames on. On a TextFrame it reports an error: through `push_error` ("report"), or as a frame
/// assembled by hand ("raw").
class Passer : public FrameProcessor {
 public:
  explicit Passer(std::string mode = "") : FrameProcessor({}, "Passer"), mode_(std::move(mode)) {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* text = frame_cast<TextFrame>(frame)) {
      if (mode_ == "report")
        co_await push_error(text->text, std::make_exception_ptr(std::runtime_error("x")), false,
                            ErrorCategory::RateLimit);
      else if (mode_ == "raw")
        co_await push_frame(std::make_shared<ErrorFrame>(text->text), FrameDirection::Upstream);
      co_return;
    }
    co_await push_frame(frame, direction);
  }

 private:
  std::string mode_;
};

std::function<double()> counting_clock() {
  auto t = std::make_shared<double>(100.0);
  return [t] { return *t += 1.0; };
}

FramePtr settle() { return std::make_shared<SleepFrame>(0.05); }

const FunctionCallEvent* find(const std::vector<FunctionCallEvent>& events, FunctionCallEventKind kind,
                              const std::string& id) {
  for (auto& e : events)
    if (e.kind == kind && e.tool_call_id == id) return &e;
  return nullptr;
}

std::vector<FunctionCallEvent> run_calls(bool include_arguments, bool include_results) {
  auto observer = std::make_shared<FunctionCallObserver>(include_arguments, include_results, counting_clock());
  std::vector<FunctionCallEvent> events;
  observer->add_event_handler("on_function_call_event", [&](FunctionCallEvent e) { events.push_back(std::move(e)); });

  auto started = std::make_shared<FunctionCallsStartedFrame>();
  for (auto id : {"c1", "c2"}) {
    FunctionCallFromLLM call;
    call.function_name = std::string("fn_") + id;
    call.tool_call_id = id;
    call.arguments = json::object{{"city", "Paris"}};
    started->function_calls.push_back(std::move(call));
  }
  auto progress = std::make_shared<FunctionCallInProgressFrame>();
  progress->function_name = "fn_c1";
  progress->tool_call_id = "c1";
  progress->group_id = "g1";
  progress->cancel_on_interruption = true;
  progress->arguments = json::object{{"city", "Paris"}};
  auto result = std::make_shared<FunctionCallResultFrame>();
  result->function_name = "fn_c1";
  result->tool_call_id = "c1";
  result->result = json::object{{"temp", 21}};
  auto partial = std::make_shared<FunctionCallResultFrame>();
  partial->function_name = "fn_c1";
  partial->tool_call_id = "c1";
  partial->properties = FunctionCallResultProperties{.is_final = false};
  auto timeout = std::make_shared<FunctionCallCancelFrame>();
  timeout->function_name = "fn_c2";
  timeout->tool_call_id = "c2";
  timeout->run_llm = true;

  run_sync(run_test(std::make_shared<Passer>(),
                    {.frames_to_send = {started, settle(), progress, settle(), partial, settle(), result, settle(), timeout,
                                        settle()},
                     .observers = {observer}}));
  return events;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(observers)

BOOST_AUTO_TEST_CASE(error_observer_reports_an_error_where_it_is_raised) {
  auto observer = std::make_shared<ErrorObserver>(counting_clock());
  std::vector<ErrorEvent> events;
  observer->add_event_handler("on_error", [&](ErrorEvent e) { events.push_back(std::move(e)); });
  run_sync(run_test(std::make_shared<Passer>("report"),
                    {.frames_to_send = {std::make_shared<TextFrame>("rate limited"), settle()}, .observers = {observer}}));
  BOOST_REQUIRE(!events.empty());
  BOOST_TEST(events[0].message == "rate limited");
  BOOST_TEST((events[0].category == ErrorCategory::RateLimit));
  BOOST_TEST(events[0].exception_type.value_or("") == "runtime_error");
  BOOST_TEST(events[0].processor == "Passer#0");
  BOOST_TEST(events[0].processor_usable);
  BOOST_TEST(events[0].timestamp == 101.0);
  // Reported once, though the frame is pushed again by each processor on its way upstream.
  BOOST_TEST(events.size() == 1);
}

BOOST_AUTO_TEST_CASE(error_observer_attributes_a_hand_made_error_to_the_pushing_processor) {
  auto observer = std::make_shared<ErrorObserver>();
  std::vector<ErrorEvent> events;
  observer->add_event_handler("on_error", [&](ErrorEvent e) { events.push_back(std::move(e)); });
  run_sync(run_test(std::make_shared<Passer>("raw"),
                    {.frames_to_send = {std::make_shared<TextFrame>("odd"), settle()}, .observers = {observer}}));
  BOOST_REQUIRE(!events.empty());
  BOOST_TEST((events[0].category == ErrorCategory::Unknown));
  BOOST_TEST(!events[0].exception_type.has_value());
  BOOST_TEST(events[0].processor.starts_with("Passer"));
  BOOST_TEST(events[0].timestamp > 1e9);  // the system clock, by default
}

BOOST_AUTO_TEST_CASE(function_call_observer_reports_each_moment) {
  auto events = run_calls(true, false);
  auto* s1 = find(events, FunctionCallEventKind::Started, "c1");
  auto* s2 = find(events, FunctionCallEventKind::Started, "c2");
  BOOST_REQUIRE(s1 && s2);
  BOOST_TEST(s1->function_name == "fn_c1");
  BOOST_REQUIRE(s1->arguments.has_value());
  BOOST_TEST(s1->arguments->as_object().at("city").as_string() == "Paris");
  BOOST_TEST(s1->timestamp == s2->timestamp);  // one frame, one moment

  auto* p = find(events, FunctionCallEventKind::InProgress, "c1");
  BOOST_REQUIRE(p);
  BOOST_TEST(p->group_id.value_or("") == "g1");
  BOOST_TEST(p->blocking.value_or(false));
  BOOST_TEST(p->started_at.value_or(0) == s1->timestamp);

  auto* done = find(events, FunctionCallEventKind::Completed, "c1");
  BOOST_REQUIRE(done);
  BOOST_TEST(done->in_progress_at.value_or(0) == p->timestamp);
  BOOST_TEST(!done->result.has_value());  // results are off by default

  // A progress report that is not final settles nothing: one Completed in all.
  int completed = 0;
  for (auto& e : events) completed += e.kind == FunctionCallEventKind::Completed;
  BOOST_TEST(completed == 1);

  // Inference asked for by the cancel means the deadline settled it.
  auto* timed_out = find(events, FunctionCallEventKind::TimedOut, "c2");
  BOOST_REQUIRE(timed_out);
  BOOST_TEST(!timed_out->in_progress_at.has_value());  // it never ran
  BOOST_TEST(std::string(to_string(timed_out->kind)) == "function_call_timed_out");
}

BOOST_AUTO_TEST_CASE(function_call_observer_leaves_out_arguments_and_includes_results_on_request) {
  auto events = run_calls(false, true);
  BOOST_REQUIRE(find(events, FunctionCallEventKind::Started, "c1"));
  BOOST_TEST(!find(events, FunctionCallEventKind::Started, "c1")->arguments.has_value());
  BOOST_TEST(!find(events, FunctionCallEventKind::InProgress, "c1")->arguments.has_value());
  auto* done = find(events, FunctionCallEventKind::Completed, "c1");
  BOOST_REQUIRE(done && done->result.has_value());
  BOOST_TEST(done->result->as_object().at("temp").as_int64() == 21);
}

BOOST_AUTO_TEST_CASE(a_failed_call_carries_its_error_and_no_result) {
  auto observer = std::make_shared<FunctionCallObserver>(true, true, counting_clock());
  std::vector<FunctionCallEvent> events;
  observer->add_event_handler("on_function_call_event", [&](FunctionCallEvent e) { events.push_back(std::move(e)); });
  auto failed = std::make_shared<FunctionCallResultFrame>();
  failed->function_name = "fn";
  failed->tool_call_id = "c9";
  failed->result = json::object{{"x", 1}};
  failed->error = "handler raised";
  auto cancelled = std::make_shared<FunctionCallCancelFrame>();
  cancelled->function_name = "fn";
  cancelled->tool_call_id = "c10";
  run_sync(run_test(std::make_shared<Passer>(),
                    {.frames_to_send = {failed, settle(), cancelled, settle()}, .observers = {observer}}));
  auto* f = find(events, FunctionCallEventKind::Failed, "c9");
  BOOST_REQUIRE(f);
  BOOST_TEST(f->error.value_or("") == "handler raised");
  BOOST_TEST(!f->result.has_value());
  BOOST_TEST(find(events, FunctionCallEventKind::Cancelled, "c10") != nullptr);
}

BOOST_AUTO_TEST_CASE(speaking_observer_reports_each_layer_with_the_start_of_closed_stretches) {
  auto observer = std::make_shared<SpeakingObserver>(counting_clock());
  std::vector<SpeechEvent> events;
  observer->add_event_handler("on_speech_event", [&](SpeechEvent e) { events.push_back(std::move(e)); });
  auto vad_start = std::make_shared<VADUserStartedSpeakingFrame>(0.2);
  vad_start->timestamp = 1000.0;
  auto vad_stop = std::make_shared<VADUserStoppedSpeakingFrame>(0.7);
  vad_stop->timestamp = 1005.0;
  run_sync(run_test(std::make_shared<Passer>(),
                    {.frames_to_send = {vad_start, settle(), vad_stop, settle(), std::make_shared<UserStartedSpeakingFrame>(),
                                        settle(), std::make_shared<UserStoppedSpeakingFrame>(), settle(),
                                        std::make_shared<BotStartedSpeakingFrame>(), settle(),
                                        std::make_shared<InterruptionFrame>(), settle(),
                                        std::make_shared<BotStoppedSpeakingFrame>(), settle()},
                     .observers = {observer}}));
  auto find_kind = [&](SpeechEventKind kind) -> const SpeechEvent* {
    for (auto& e : events)
      if (e.kind == kind) return &e;
    return nullptr;
  };
  auto* speech_start = find_kind(SpeechEventKind::UserSpeechStarted);
  auto* speech_stop = find_kind(SpeechEventKind::UserSpeechStopped);
  BOOST_REQUIRE(speech_start && speech_stop);
  BOOST_TEST(speech_start->timestamp == 999.8, boost::test_tools::tolerance(1e-9));  // timed to when speech began
  BOOST_TEST(speech_stop->timestamp == 1004.3, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(speech_stop->started_at.value_or(0) == 999.8, boost::test_tools::tolerance(1e-9));
  auto* turn_start = find_kind(SpeechEventKind::UserTurnStarted);
  auto* turn_stop = find_kind(SpeechEventKind::UserTurnStopped);
  BOOST_REQUIRE(turn_start && turn_stop);
  BOOST_TEST(turn_stop->started_at.value_or(0) == turn_start->timestamp);
  auto* bot_stop = find_kind(SpeechEventKind::BotSpeechStopped);
  BOOST_REQUIRE(bot_stop && find_kind(SpeechEventKind::BotSpeechStarted) && find_kind(SpeechEventKind::Interruption));
  BOOST_TEST(bot_stop->started_at.value_or(0) == find_kind(SpeechEventKind::BotSpeechStarted)->timestamp);
  BOOST_TEST(!find_kind(SpeechEventKind::Interruption)->started_at.has_value());
  BOOST_TEST(events.size() == 7);
}

BOOST_AUTO_TEST_CASE(a_stretch_closing_without_an_opening_has_no_start) {
  auto observer = std::make_shared<SpeakingObserver>(counting_clock());
  std::vector<SpeechEvent> events;
  observer->add_event_handler("on_speech_event", [&](SpeechEvent e) { events.push_back(std::move(e)); });
  run_sync(run_test(std::make_shared<Passer>(),
                    {.frames_to_send = {std::make_shared<BotStoppedSpeakingFrame>(), settle()}, .observers = {observer}}));
  BOOST_REQUIRE(events.size() == 1);
  BOOST_TEST((events[0].kind == SpeechEventKind::BotSpeechStopped));
  BOOST_TEST(!events[0].started_at.has_value());
  BOOST_TEST(std::string(to_string(events[0].kind)) == "bot_speech_stopped");
}

BOOST_AUTO_TEST_CASE(bot_speech_observer_reports_spoken_text_and_when_speech_ends) {
  auto observer = std::make_shared<BotSpeechObserver>();
  std::vector<std::string> texts;
  std::vector<bool> ended;
  observer->add_event_handler("on_bot_text", [&](std::shared_ptr<TTSTextFrame> f) { texts.push_back(f->text); });
  observer->add_event_handler("on_bot_speech_ended", [&](bool interrupted) { ended.push_back(interrupted); });
  auto sound = std::make_shared<TTSTextFrame>("[laugh]", TextType::EXPRESSION_SOUND);
  run_sync(run_test(std::make_shared<Passer>(),
                    {.frames_to_send = {std::make_shared<TTSStartedFrame>(), settle(),
                                        std::make_shared<TTSTextFrame>("Hello", TextType::WORD), settle(), sound, settle(),
                                        std::make_shared<TTSTextFrame>("   ", TextType::WORD), settle(),
                                        std::make_shared<BotStoppedSpeakingFrame>(), settle()},
                     .observers = {observer}}));
  BOOST_TEST(texts == std::vector<std::string>{"Hello"});  // no expression sound, no blank text
  BOOST_TEST(ended == std::vector<bool>{false});
}

BOOST_AUTO_TEST_CASE(bot_speech_observer_ends_speech_on_interruption_and_drops_the_cut_off_text) {
  auto observer = std::make_shared<BotSpeechObserver>();
  std::vector<std::string> texts;
  std::vector<bool> ended;
  observer->add_event_handler("on_bot_text", [&](std::shared_ptr<TTSTextFrame> f) { texts.push_back(f->text); });
  observer->add_event_handler("on_bot_speech_ended", [&](bool interrupted) { ended.push_back(interrupted); });
  auto kept = std::make_shared<TTSTextFrame>("kept", TextType::WORD);
  kept->interruptible = false;
  run_sync(run_test(std::make_shared<Passer>(),
                    {.frames_to_send = {std::make_shared<TTSTextFrame>("first", TextType::WORD), settle(),
                                        std::make_shared<InterruptionFrame>(), settle(),
                                        std::make_shared<TTSTextFrame>("cut off", TextType::WORD), settle(), kept, settle(),
                                        std::make_shared<TTSStartedFrame>(), settle(),
                                        std::make_shared<TTSTextFrame>("next", TextType::WORD), settle(),
                                        std::make_shared<BotStoppedSpeakingFrame>(), settle()},
                     .observers = {observer}}));
  // "cut off" is the old reply's; uninterruptible text plays on; the next reply starts with TTSStartedFrame.
  BOOST_TEST(texts == (std::vector<std::string>{"first", "kept", "next"}));
  BOOST_TEST(ended == (std::vector<bool>{true, false}));
}

BOOST_AUTO_TEST_CASE(service_metrics_observer_reports_latency_and_usage_records) {
  auto observer = std::make_shared<ServiceMetricsObserver>(counting_clock());
  std::vector<ServiceLatencyRecord> latencies;
  std::vector<ServiceUsageRecord> usages;
  observer->add_event_handler("on_service_latency", [&](ServiceLatencyRecord r) { latencies.push_back(std::move(r)); });
  observer->add_event_handler("on_service_usage", [&](ServiceUsageRecord r) { usages.push_back(std::move(r)); });

  auto named = [](auto data, std::string processor, std::optional<std::string> model = std::nullopt) {
    data->processor = std::move(processor);
    data->model = std::move(model);
    return std::static_pointer_cast<MetricsData>(data);
  };
  auto ttfb = std::make_shared<TTFBMetricsData>();
  ttfb->value = 0.25;
  auto ttfa = std::make_shared<TTFAMetricsData>();
  ttfa->ttfa = 0.9;
  ttfa->ttfb = 0.3;
  ttfa->leading_silence = 0.1;
  auto ttfat = std::make_shared<TTFATMetricsData>();
  ttfat->ttfat = 1.5;
  ttfat->ttfb = 0.5;
  ttfat->thinking_time = 1.0;
  auto processing = std::make_shared<ProcessingMetricsData>();
  processing->value = 0.01;
  auto llm = std::make_shared<LLMUsageMetricsData>();
  llm->value.prompt_tokens = 10;
  llm->value.completion_tokens = 5;
  llm->value.total_tokens = 15;
  llm->value.cache_read_input_tokens = 4;
  llm->value.cache_read_input_audio_tokens = 2;
  auto stt = std::make_shared<STTUsageMetricsData>();
  stt->value.audio_seconds = 3.5;
  auto tts = std::make_shared<TTSUsageMetricsData>();
  tts->value = 42;

  auto frame = std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{
      named(ttfb, "LLM#0", "gpt"), named(ttfa, "TTS#0"), named(ttfat, "LLM#0", "gpt"), named(processing, "LLM#0"),
      named(llm, "LLM#0", "gpt"), named(stt, "STT#0"), named(tts, "TTS#0", "voice")});
  run_sync(run_test(std::make_shared<Passer>(), {.frames_to_send = {frame, settle()}, .observers = {observer}}));

  // Processing time is not reported; the other six metrics are, in order within each stream.
  BOOST_REQUIRE(latencies.size() == 3);
  BOOST_TEST(std::string(to_string(latencies[0].kind)) == "ttfb");
  BOOST_TEST(latencies[0].seconds == 0.25);
  BOOST_TEST(latencies[0].processor == "LLM#0");
  BOOST_TEST(latencies[0].model.value_or("") == "gpt");
  BOOST_TEST(!latencies[0].ttfb_secs.has_value());
  BOOST_TEST((latencies[1].kind == ServiceLatencyKind::TTFA));
  BOOST_TEST(latencies[1].seconds == 0.9);
  BOOST_TEST(latencies[1].ttfb_secs.value_or(0) == 0.3);
  BOOST_TEST(latencies[1].leading_silence_secs.value_or(0) == 0.1);
  BOOST_TEST((latencies[2].kind == ServiceLatencyKind::TTFAT));
  BOOST_TEST(latencies[2].seconds == 1.5);
  BOOST_TEST(latencies[2].thinking_time_secs.value_or(0) == 1.0);
  BOOST_TEST(!latencies[2].leading_silence_secs.has_value());

  BOOST_REQUIRE(usages.size() == 3);
  BOOST_TEST((usages[0].kind == ServiceUsageKind::LLM));
  BOOST_TEST(usages[0].prompt_tokens.value_or(0) == 10);
  BOOST_TEST(usages[0].total_tokens.value_or(0) == 15);
  BOOST_TEST(usages[0].cache_read_input_tokens.value_or(0) == 4);
  BOOST_TEST(usages[0].cache_read_input_audio_tokens.value_or(0) == 2);
  BOOST_TEST(!usages[0].reasoning_tokens.has_value());
  BOOST_TEST(!usages[0].characters.has_value());
  BOOST_TEST((usages[1].kind == ServiceUsageKind::STT));
  BOOST_TEST(usages[1].audio_seconds.value_or(0) == 3.5);
  BOOST_TEST((usages[2].kind == ServiceUsageKind::TTS));
  BOOST_TEST(usages[2].characters.value_or(0) == 42);
  BOOST_TEST(usages[2].model.value_or("") == "voice");
  BOOST_TEST(std::string(to_string(usages[2].kind)) == "tts");
}

namespace {

/// Drives a UserBotLatencyObserver by hand with a clock the test sets, so intervals need no waiting.
struct LatencyRig {
  double t = 0;
  std::shared_ptr<UserBotLatencyObserver> observer =
      std::make_shared<UserBotLatencyObserver>(0.005, [this] { return t; });
  std::shared_ptr<Passer> stt = std::make_shared<Passer>(), llm = std::make_shared<Passer>(),
                          tts = std::make_shared<Passer>(), transport = std::make_shared<Passer>();
  std::vector<double> measured, first_speech;
  std::vector<LatencyBreakdown> breakdowns;

  LatencyRig() {
    observer->add_event_handler("on_latency_measured", [this](double v) { measured.push_back(v); });
    observer->add_event_handler("on_first_bot_speech_latency", [this](double v) { first_speech.push_back(v); });
    observer->add_event_handler("on_latency_breakdown", [this](LatencyBreakdown b) { breakdowns.push_back(std::move(b)); });
  }
  void push(double at, std::shared_ptr<Passer> from, FramePtr frame) {
    t = at;
    FramePushed data{from.get(), nullptr, std::move(frame), FrameDirection::Downstream, 0};
    run_sync(observer->on_push_frame(data));
  }
  void ttfb(double at, std::shared_ptr<Passer> from, double value) {
    auto d = std::make_shared<TTFBMetricsData>();
    d->processor = from->name();
    d->value = value;
    push(at, from, std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d}));
  }
  void vad_stopped(double at, double stop_secs) {
    auto f = std::make_shared<VADUserStoppedSpeakingFrame>(stop_secs);
    f->timestamp = at;
    push(at, transport, f);
  }
  static const LatencyContribution* find(const LatencyBreakdown& b, const std::string& label) {
    for (auto& c : b.contributions)
      if (c.label == label) return &c;
    return nullptr;
  }
};

}  // namespace

BOOST_AUTO_TEST_CASE(user_bot_latency_names_every_part_of_a_turn) {
  LatencyRig r;
  r.vad_stopped(10.0, 0.2);
  r.push(10.1, r.stt, std::make_shared<TranscriptionFrame>("hello", "u", "ts"));
  r.push(10.3, r.transport, std::make_shared<UserStoppedSpeakingFrame>());
  r.push(10.4, r.llm, std::make_shared<LLMFullResponseStartFrame>());
  r.ttfb(10.6, r.llm, 0.15);
  r.push(10.7, r.llm, std::make_shared<LLMTextFrame>("Hi."));
  r.push(10.9, r.tts, std::make_shared<TTSAudioRawFrame>());
  r.push(11.0, r.transport, std::make_shared<BotStartedSpeakingFrame>());

  BOOST_REQUIRE(r.measured.size() == 1);
  BOOST_TEST(r.measured[0] == 1.2, boost::test_tools::tolerance(1e-9));
  BOOST_REQUIRE(r.breakdowns.size() == 1);
  auto& b = r.breakdowns[0];
  BOOST_TEST(b.total_secs == 1.2, boost::test_tools::tolerance(1e-9));
  BOOST_TEST((b.measured_from && *b.measured_from == MeasuredFrom::UserSilence));
  BOOST_TEST(b.user_turn_secs.value_or(0) == 0.5, boost::test_tools::tolerance(1e-9));
  BOOST_REQUIRE(b.ttfb.size() == 1);
  BOOST_TEST(b.ttfb[0].duration_secs == 0.15);

  auto endpoint = LatencyRig::find(b, "endpointing wait");
  BOOST_REQUIRE(endpoint);
  BOOST_TEST(endpoint->owner == "config: VAD stop_secs");
  BOOST_TEST((endpoint->owner_kind == LatencyOwnerKind::Setting));
  BOOST_TEST(endpoint->duration_secs == 0.2, boost::test_tools::tolerance(1e-9));
  auto transcription = LatencyRig::find(b, "transcription");
  BOOST_REQUIRE(transcription);
  BOOST_TEST(transcription->owner == r.stt->name());
  // The LLM's first chunk and its first text meet, so inference is one stretch from request to first text.
  auto inference = LatencyRig::find(b, "LLM inference");
  BOOST_REQUIRE(inference);
  BOOST_TEST(inference->owner == r.llm->name());
  BOOST_TEST(inference->duration_secs == 0.3, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(LatencyRig::find(b, "turn detection")->owner == "config: user turn strategies");
  BOOST_TEST(LatencyRig::find(b, "speech synthesis")->owner == r.tts->name());
  BOOST_TEST(LatencyRig::find(b, "output transport")->owner == r.transport->name());
  BOOST_TEST(!LatencyRig::find(b, "pipeline"));  // the named parts cover the interval

  auto lines = b.turn_contribution_lines();
  BOOST_REQUIRE(lines.size() == b.contributions.size() + 1);
  BOOST_TEST(lines.back() == " 1.200s  TOTAL");
  BOOST_TEST(lines.front() == " 0.200s  endpointing wait     [config: VAD stop_secs]");
}

BOOST_AUTO_TEST_CASE(user_bot_latency_times_a_greeting_from_the_client_connecting) {
  LatencyRig r;
  r.t = 1.0;
  run_sync(r.observer->on_pipeline_started());
  r.push(2.0, r.transport, std::make_shared<ClientConnectedFrame>());
  r.push(2.5, r.llm, std::make_shared<LLMFullResponseStartFrame>());
  r.push(2.7, r.llm, std::make_shared<LLMTextFrame>("Hi."));
  r.push(2.9, r.tts, std::make_shared<TTSAudioRawFrame>());
  r.push(3.0, r.transport, std::make_shared<BotStartedSpeakingFrame>());

  BOOST_REQUIRE(r.first_speech.size() == 1);
  BOOST_TEST(r.first_speech[0] == 1.0, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(r.measured.empty());  // no user turn
  BOOST_REQUIRE(r.breakdowns.size() == 1);
  auto& b = r.breakdowns[0];
  BOOST_TEST((b.measured_from && *b.measured_from == MeasuredFrom::ClientConnected));
  BOOST_TEST(LatencyRig::find(b, "first request")->owner == "bot");
  // The request-to-text stretch has no entry in the table, so it is reported as pipeline time.
  auto pipeline = LatencyRig::find(b, "pipeline");
  BOOST_REQUIRE(pipeline);
  BOOST_TEST((pipeline->owner_kind == LatencyOwnerKind::Pipeline));
  BOOST_TEST(pipeline->duration_secs == 0.2, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(b.total_secs == 1.0, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(b.turn_contribution_lines().back() == " 1.000s  TOTAL (from client connected)");
}

BOOST_AUTO_TEST_CASE(user_bot_latency_reports_function_handlers_and_ignores_a_user_who_speaks_again) {
  LatencyRig r;
  r.vad_stopped(10.0, 0.0);
  r.push(10.1, r.llm, std::make_shared<LLMFullResponseStartFrame>());
  r.ttfb(10.2, r.llm, 0.1);
  auto call = std::make_shared<FunctionCallInProgressFrame>();
  call->function_name = "get_weather";
  call->tool_call_id = "c1";
  r.push(10.3, r.llm, call);
  auto result = std::make_shared<FunctionCallResultFrame>();
  result->tool_call_id = "c1";
  r.push(10.6, r.llm, result);
  r.push(10.7, r.llm, std::make_shared<LLMTextFrame>("Sunny."));
  r.push(10.8, r.tts, std::make_shared<TTSAudioRawFrame>());
  r.push(10.9, r.transport, std::make_shared<BotStartedSpeakingFrame>());

  BOOST_REQUIRE(r.breakdowns.size() == 1);
  auto& b = r.breakdowns[0];
  BOOST_REQUIRE(b.function_calls.size() == 1);
  BOOST_TEST(b.function_calls[0].duration_secs == 0.3, boost::test_tools::tolerance(1e-9));
  auto handler = LatencyRig::find(b, "function handler");
  BOOST_REQUIRE(handler);
  BOOST_TEST(handler->owner == "get_weather");
  BOOST_TEST(LatencyRig::find(b, "LLM tool call")->owner == r.llm->name());
  // Request-to-first-chunk is named, but VAD stop to request and handler end to text have no entry.
  BOOST_TEST(LatencyRig::find(b, "pipeline")->duration_secs == 0.2, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(b.total_secs == 0.9, boost::test_tools::tolerance(1e-9));

  // A user who speaks again before the bot answers abandons the measurement.
  r.vad_stopped(20.0, 0.0);
  r.push(20.5, r.transport, std::make_shared<VADUserStartedSpeakingFrame>());
  r.push(21.0, r.transport, std::make_shared<BotStartedSpeakingFrame>());
  BOOST_TEST(r.measured.size() == 1);
  BOOST_TEST(r.breakdowns.size() == 1);
}

BOOST_AUTO_TEST_SUITE_END()
