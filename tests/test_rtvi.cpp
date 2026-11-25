#include <boost/test/unit_test.hpp>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/loopback_transport.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

class PassThrough : public FrameProcessor {
 public:
  PassThrough() : FrameProcessor({}, "PassThrough") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    co_await push_frame(frame, direction);
  }
};

std::vector<json::object> rtvi_messages(const std::vector<FramePtr>& frames) {
  std::vector<json::object> out;
  for (auto& f : frames)
    if (auto* m = frame_cast<OutputTransportMessageUrgentFrame>(f)) out.push_back(m->message.as_object());
  return out;
}

bool has_type(const std::vector<json::object>& msgs, const std::string& type) {
  for (auto& m : msgs)
    if (m.at("type").as_string() == type) return true;
  return false;
}

/// A TTS that is never asked to speak.
class SilentTTS : public TTSService {
 public:
  SilentTTS() : TTSService(json::object{}, {}, "SilentTTS") {}
  Awaitable<void> run_tts(const std::string&, const std::string&) override { co_return; }
};

std::vector<json::object> of_type(const std::vector<FramePtr>& frames, const std::string& type) {
  std::vector<json::object> out;
  for (auto& m : rtvi_messages(frames))
    if (m.at("type").as_string() == type) out.push_back(m);
  return out;
}

RunTestResult send_to_bot(const std::string& type, json::object data) {
  return run_sync(run_test(std::make_shared<PassThrough>(),
                           {.frames_to_send = {std::make_shared<InputTransportMessageFrame>(rtvi::message(type, data, "a1")),
                                               std::make_shared<SleepFrame>(0.1)},
                            .enable_rtvi = true}));
}

size_t audio_frames(const RunTestResult& result) {
  size_t count = 0;
  for (auto& f : result.down)
    if (is<InputAudioRawFrame>(f)) ++count;
  return count;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(rtvi_protocol)

BOOST_AUTO_TEST_CASE(only_the_final_result_stops_a_function_call) {
  auto result_frame = [](const char* value, bool is_final) {
    auto f = std::make_shared<FunctionCallResultFrame>();
    f->function_name = "lookup";
    f->tool_call_id = "c1";
    f->result = value;
    f->properties.emplace();
    f->properties->is_final = is_final;
    return f;
  };
  auto result = run_sync(run_test(std::make_shared<PassThrough>(),
                                  {.frames_to_send = {result_frame("half", false), result_frame("done", true),
                                                      std::make_shared<SleepFrame>(0.05)},
                                   .enable_rtvi = true}));
  auto stopped = of_type(result.down, "llm-function-call-stopped");
  BOOST_REQUIRE(stopped.size() == 1);
  BOOST_TEST(stopped[0].at("data").at("result").as_string() == "done");
}

BOOST_AUTO_TEST_CASE(raw_audio_goes_into_the_pipeline) {
  auto one = send_to_bot("raw-audio", {{"base64Audio", "AAAAAA=="}, {"sampleRate", 16000}, {"numChannels", 1}});
  BOOST_TEST(audio_frames(one) == 1u);
  auto batch = send_to_bot("raw-audio-batch", {{"base64AudioBatch", json::array{"AAA=", "AAA="}},
                                               {"sampleRate", 16000}, {"numChannels", 1}});
  BOOST_TEST(audio_frames(batch) == 2u);
}

BOOST_AUTO_TEST_CASE(malformed_raw_audio_is_answered_and_pushes_nothing) {
  std::vector<json::object> bad;
  bad.push_back({{"base64AudioBatch", json::array{"AAA=", "!!!!"}}, {"sampleRate", 16000}, {"numChannels", 1}});
  bad.push_back({{"base64Audio", "AAA="}, {"numChannels", 1}});
  bad.push_back({{"sampleRate", 16000}, {"numChannels", 1}});
  bad.push_back({{"base64Audio", "AA=="}, {"sampleRate", 16000}, {"numChannels", 1}});  // one byte: half a sample
  for (auto& data : bad) {
    auto result = send_to_bot("raw-audio-batch", data);
    BOOST_TEST_CONTEXT(json::serialize(data)) {
      BOOST_TEST(audio_frames(result) == 0u);
      BOOST_TEST(of_type(result.down, "error-response").size() == 1u);
    }
  }
}

BOOST_AUTO_TEST_CASE(bot_ready_reports_what_the_transports_do) {
  LoopbackTransport transport;
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{transport.input(), transport.output()});
  json::object ready = rtvi::message("client-ready", json::object{{"version", "2.0.0"}}, "abc");
  auto result = run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<InputTransportMessageFrame>(ready),
                                                                std::make_shared<SleepFrame>(0.1)},
                                             .enable_rtvi = true}));
  // The message reaches the client through the output transport.
  auto messages = transport.client_messages_of_type("bot-ready");
  BOOST_REQUIRE(messages.size() == 1);
  auto& c = messages[0].at("data").as_object().at("capabilities").as_object();
  BOOST_TEST(c.at("audio_in").as_bool());
  BOOST_TEST(c.at("audio_out").as_bool());
  BOOST_TEST(!c.at("video_in").as_bool());
  BOOST_TEST(!c.at("screen_in").as_bool());
  BOOST_TEST(!c.at("metrics").as_bool());
}

BOOST_AUTO_TEST_CASE(unspoken_replies_reach_bot_output_and_the_context_as_sentences) {
  LoopbackTransport transport;
  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair pair(context);
  auto pipeline = std::make_shared<Pipeline>(
      std::vector<FrameProcessorPtr>{std::make_shared<SilentTTS>(), transport.output(), pair.assistant()});
  auto start = std::make_shared<LLMFullResponseStartFrame>();
  auto first = std::make_shared<LLMTextFrame>("Hello there. How");
  auto second = std::make_shared<LLMTextFrame>(" are you?");
  auto end = std::make_shared<LLMFullResponseEndFrame>();
  start->skip_tts = first->skip_tts = second->skip_tts = end->skip_tts = true;
  run_sync(run_test(pipeline, {.frames_to_send = {start, first, second, end, std::make_shared<SleepFrame>(0.2)},
                               .enable_rtvi = true}));
  auto output = transport.client_messages_of_type("bot-output");
  BOOST_REQUIRE(output.size() == 2);
  BOOST_TEST(output[0].at("data").at("text").as_string() == "Hello there.");
  BOOST_TEST(output[1].at("data").at("text").as_string() == "How are you?");
  BOOST_TEST(!output[0].at("data").at("spoken").as_bool());
  BOOST_TEST(!output[0].at("data").at("will_be_spoken").as_bool());
  BOOST_REQUIRE(context->messages().size() == 1);
  BOOST_TEST(context->messages()[0].at("content").as_string() == "Hello there. How are you?");
}

BOOST_AUTO_TEST_CASE(client_ready_gets_bot_ready) {
  json::object ready = rtvi::message("client-ready", json::object{{"version", "2.0.0"}}, "abc");
  auto result = run_sync(run_test(std::make_shared<PassThrough>(),
                                  {.frames_to_send = {std::make_shared<InputTransportMessageFrame>(ready),
                                                      std::make_shared<SleepFrame>(0.05)},
                                   .enable_rtvi = true}));
  auto msgs = rtvi_messages(result.down);
  BOOST_REQUIRE(has_type(msgs, "bot-ready"));
  for (auto& m : msgs)
    if (m.at("type").as_string() == "bot-ready") BOOST_TEST(m.at("id").as_string() == "abc");
}

BOOST_AUTO_TEST_CASE(send_text_appends_user_message) {
  json::object send = rtvi::message("send-text", json::object{{"content", "hello bot"}}, "m1");
  auto result = run_sync(run_test(std::make_shared<PassThrough>(),
                                  {.frames_to_send = {std::make_shared<InputTransportMessageFrame>(send),
                                                      std::make_shared<SleepFrame>(0.1)},
                                   .enable_rtvi = true}));
  bool appended = false;
  for (auto& f : result.down) {
    if (auto* a = frame_cast<LLMMessagesAppendFrame>(f)) {
      appended = a->messages[0].as_object().at("content").as_string() == "hello bot";
      BOOST_TEST(a->run_llm.value_or(false));
    }
  }
  BOOST_TEST(appended);
  BOOST_TEST(has_type(rtvi_messages(result.down), "user-input"));
}

BOOST_AUTO_TEST_CASE(observer_reports_speaking_and_transcripts) {
  auto result = run_sync(run_test(
      std::make_shared<PassThrough>(),
      {.frames_to_send = {std::make_shared<UserStartedSpeakingFrame>(),
                          std::make_shared<TranscriptionFrame>("hi there", "u1", "t"),
                          std::make_shared<UserStoppedSpeakingFrame>(), std::make_shared<SleepFrame>(0.1)},
       .enable_rtvi = true}));
  auto msgs = rtvi_messages(result.down);
  BOOST_TEST(has_type(msgs, "user-started-speaking"));
  BOOST_TEST(has_type(msgs, "user-transcription"));
  BOOST_TEST(has_type(msgs, "user-stopped-speaking"));
}

BOOST_AUTO_TEST_CASE(observer_params_given_to_the_worker_turn_off_user_transcriptions_only) {
  RTVIObserverParams params;
  params.user_transcription_enabled = false;
  RunTestOptions options;
  options.frames_to_send = {std::make_shared<BotStartedSpeakingFrame>(),
                            std::make_shared<UserStartedSpeakingFrame>(),
                            std::make_shared<TranscriptionFrame>("hi there", "u1", "t"),
                            std::make_shared<UserStoppedSpeakingFrame>(), std::make_shared<SleepFrame>(0.1)};
  options.enable_rtvi = true;
  options.rtvi_observer_params = params;
  auto result = run_sync(run_test(std::make_shared<PassThrough>(), std::move(options)));
  auto msgs = rtvi_messages(result.down);
  BOOST_TEST(!has_type(msgs, "user-transcription"));
  BOOST_TEST(has_type(msgs, "bot-started-speaking"));
  BOOST_TEST(has_type(msgs, "user-started-speaking"));
  BOOST_TEST(has_type(msgs, "user-stopped-speaking"));
}

BOOST_AUTO_TEST_CASE(observer_params_are_ignored_when_rtvi_is_not_enabled) {
  RTVIObserverParams params;
  params.user_transcription_enabled = false;
  RunTestOptions options;
  options.frames_to_send = {std::make_shared<UserStartedSpeakingFrame>(),
                            std::make_shared<TranscriptionFrame>("hi there", "u1", "t"), std::make_shared<SleepFrame>(0.1)};
  options.enable_rtvi = false;
  options.rtvi_observer_params = params;
  auto result = run_sync(run_test(std::make_shared<PassThrough>(), std::move(options)));
  BOOST_TEST(rtvi_messages(result.down).empty());
}

BOOST_AUTO_TEST_SUITE_END()
