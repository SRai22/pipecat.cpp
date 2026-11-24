#include <boost/test/unit_test.hpp>

#include <memory>
#include <string>
#include <vector>

#include "pipecat/processors/aggregators/async_tool_messages.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::shared_ptr<FunctionCallInProgressFrame> in_progress(bool async = true) {
  auto f = std::make_shared<FunctionCallInProgressFrame>();
  f->function_name = "lookup";
  f->tool_call_id = "call_1";
  f->arguments = json::object{};
  f->cancel_on_interruption = !async;
  return f;
}

std::shared_ptr<FunctionCallResultFrame> result_frame(json::value result = "sunny") {
  auto f = std::make_shared<FunctionCallResultFrame>();
  f->function_name = "lookup";
  f->tool_call_id = "call_1";
  f->result = std::move(result);
  f->run_llm = false;
  return f;
}

std::shared_ptr<LLMMessagesAppendFrame> user_says(const std::string& text, std::optional<bool> run_llm = std::nullopt) {
  return std::make_shared<LLMMessagesAppendFrame>(
      json::array{json::object{{"role", "user"}, {"content", text}}}, run_llm);
}

/// Sends the frames through an assistant aggregator and returns its context's messages and what went upstream.
struct Outcome {
  json::array messages;
  size_t context_frames_up = 0;
  std::vector<FramePtr> up;
};

Outcome run_aggregator(std::vector<FramePtr> frames) {
  auto context = std::make_shared<LLMContext>();
  auto aggregator = std::make_shared<LLMAssistantAggregator>(context, LLMAssistantAggregatorParams{});
  frames.push_back(std::make_shared<SleepFrame>(0.1));
  auto result = run_sync(run_test(aggregator, {.frames_to_send = std::move(frames)}));
  Outcome out{context->messages(), 0, result.up};
  for (auto& f : result.up) out.context_frames_up += is<LLMContextFrame>(f);
  return out;
}

std::string content_of(const json::value& message) { return std::string(message.as_object().at("content").as_string()); }

}  // namespace

BOOST_AUTO_TEST_SUITE(async_tools)

BOOST_AUTO_TEST_CASE(a_result_before_the_conversation_moves_on_settles_the_placeholder) {
  auto out = run_aggregator({in_progress(), result_frame()});
  // The assistant tool call and its tool message; no developer message.
  BOOST_REQUIRE_EQUAL(out.messages.size(), 2u);
  BOOST_TEST(out.messages[1].as_object().at("role").as_string() == "tool");
  BOOST_TEST(content_of(out.messages[1]) == "\"sunny\"");
}

BOOST_AUTO_TEST_CASE(a_result_after_the_user_spoke_goes_in_a_developer_message) {
  auto out = run_aggregator({in_progress(), user_says("and tomorrow?"), result_frame()});
  BOOST_REQUIRE_EQUAL(out.messages.size(), 4u);
  auto placeholder = async_tool_messages::parse_message(out.messages[1]);
  BOOST_REQUIRE(placeholder);
  BOOST_TEST((placeholder->kind == async_tool_messages::Kind::Started));
  BOOST_TEST(out.messages[3].as_object().at("role").as_string() == "developer");
  auto final = async_tool_messages::parse_message(out.messages[3]);
  BOOST_REQUIRE(final);
  BOOST_TEST((final->kind == async_tool_messages::Kind::Final));
  BOOST_TEST(final->tool_call_id == "call_1");
  BOOST_TEST(*final->result == "\"sunny\"");
}

BOOST_AUTO_TEST_CASE(an_intermediate_result_defers_the_final_one) {
  auto partial = result_frame("partial");
  partial->properties = FunctionCallResultProperties{};
  partial->properties->is_final = false;
  auto out = run_aggregator({in_progress(), partial, result_frame()});
  BOOST_REQUIRE_EQUAL(out.messages.size(), 4u);
  BOOST_TEST((async_tool_messages::parse_message(out.messages[2])->kind == async_tool_messages::Kind::Intermediate));
  BOOST_TEST((async_tool_messages::parse_message(out.messages[3])->kind == async_tool_messages::Kind::Final));
}

BOOST_AUTO_TEST_CASE(a_cancelled_async_call_gets_a_cancellation_notice) {
  auto cancel = std::make_shared<FunctionCallCancelFrame>();
  cancel->function_name = "lookup";
  cancel->tool_call_id = "call_1";
  auto out = run_aggregator({in_progress(), std::make_shared<SleepFrame>(0.05), cancel});
  BOOST_REQUIRE_EQUAL(out.messages.size(), 3u);
  auto notice = async_tool_messages::parse_message(out.messages[2]);
  BOOST_REQUIRE(notice);
  BOOST_TEST((notice->kind == async_tool_messages::Kind::Final));
  BOOST_TEST(notice->result->substr(0, 9) == "CANCELLED");
}

BOOST_AUTO_TEST_CASE(an_append_that_runs_the_llm_waits_for_the_bot_to_stop_speaking) {
  auto out = run_aggregator({std::make_shared<BotStartedSpeakingFrame>(), user_says("hello", true),
                             std::make_shared<SleepFrame>(0.1)});
  BOOST_TEST(out.context_frames_up == 0u);
  auto after = run_aggregator({std::make_shared<BotStartedSpeakingFrame>(), user_says("hello", true),
                               std::make_shared<SleepFrame>(0.1), std::make_shared<BotStoppedSpeakingFrame>()});
  BOOST_TEST(after.context_frames_up == 1u);
}

BOOST_AUTO_TEST_CASE(an_append_that_runs_the_llm_waits_for_the_user_to_finish) {
  auto out = run_aggregator({std::make_shared<UserStartedSpeakingFrame>(), user_says("hello", true)});
  BOOST_TEST(out.context_frames_up == 0u);
  auto idle = run_aggregator({user_says("hello", true)});
  BOOST_TEST(idle.context_frames_up == 1u);
}

BOOST_AUTO_TEST_SUITE_END()
