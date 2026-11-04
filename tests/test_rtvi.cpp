#include <boost/test/unit_test.hpp>

#include "pipecat/processors/frameworks/rtvi.hpp"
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

}  // namespace

BOOST_AUTO_TEST_SUITE(rtvi_protocol)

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
