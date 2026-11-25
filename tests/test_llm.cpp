#include <boost/test/unit_test.hpp>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Answers with fixed text, or with a function call when the last message is
/// from the user and `call_function` is set.
class MockLLMService : public LLMService {
 public:
  explicit MockLLMService(bool call_function = false)
      : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "MockLLMService"),
        call_function_(call_function) {}

  int inferences = 0;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    ++inferences;
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    auto& last = context->messages().back().as_object();
    if (call_function_ && last.at("role").as_string() == "user") {
      FunctionCallFromLLM call{"get_weather", "call_1", json::object{{"city", "Paris"}}, context};
      std::vector<FunctionCallFromLLM> calls{call};
      co_await run_function_calls(std::move(calls));
    } else {
      co_await push_llm_text("Hi ");
      co_await push_llm_text("there.");
    }
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }

 private:
  bool call_function_;
};

std::string role_of(const json::value& m) { return std::string(m.as_object().at("role").as_string()); }

}  // namespace

BOOST_AUTO_TEST_SUITE(llm)

BOOST_AUTO_TEST_CASE(user_turn_writes_context_and_runs_llm) {
  auto context = std::make_shared<LLMContext>();
  auto user = std::make_shared<LLMUserAggregator>(context);
  auto t = std::make_shared<TranscriptionFrame>("Hello world", "user", time_now_iso8601());
  auto result = run_sync(run_test(user, {.frames_to_send = {std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                                                            t, std::make_shared<VADUserStoppedSpeakingFrame>(0.2),
                                                            std::make_shared<SleepFrame>(0.9)}}));
  BOOST_REQUIRE_EQUAL(context->messages().size(), 1u);
  BOOST_TEST(role_of(context->messages()[0]) == "user");
  BOOST_TEST(context->messages()[0].as_object().at("content").as_string() == "Hello world");
  bool saw_context = false, saw_started = false, saw_stopped = false, saw_interruption = false;
  for (auto& f : result.down) {
    saw_context |= is<LLMContextFrame>(f);
    saw_started |= is<UserStartedSpeakingFrame>(f);
    saw_stopped |= is<UserStoppedSpeakingFrame>(f);
    saw_interruption |= is<InterruptionFrame>(f);
  }
  BOOST_TEST(saw_context);
  BOOST_TEST(saw_started);
  BOOST_TEST(saw_stopped);
  BOOST_TEST(saw_interruption);
}

BOOST_AUTO_TEST_CASE(assistant_aggregates_llm_response) {
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Hi"}}});
  LLMContextAggregatorPair pair(context);
  auto llm = std::make_shared<MockLLMService>();
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.user(), llm, pair.assistant()});
  std::optional<AssistantTurnStoppedMessage> stopped;
  pair.assistant()->add_event_handler("on_assistant_turn_stopped", [&](AssistantTurnStoppedMessage m) { stopped = m; });
  run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<LLMRunFrame>(), std::make_shared<SleepFrame>(0.1)}}));
  BOOST_REQUIRE_EQUAL(context->messages().size(), 2u);
  BOOST_TEST(role_of(context->messages()[1]) == "assistant");
  BOOST_TEST(context->messages()[1].as_object().at("content").as_string() == "Hi there.");
  BOOST_REQUIRE(stopped.has_value());
  BOOST_TEST(stopped->content == "Hi there.");
}

BOOST_AUTO_TEST_CASE(user_backchannel_is_reported_and_kept_out_of_the_context) {
  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair pair(context);
  std::optional<UserBackchannelMessage> got;
  pair.user()->add_event_handler("on_user_backchannel", [&](UserBackchannelMessage m) { got = m; });
  auto f = std::make_shared<UserBackchannelFrame>();
  f->text = "mhm";
  f->user_id = "u1";
  f->timestamp = "t0";
  auto result = run_sync(run_test(pair.user(), {.frames_to_send = {f}}));
  BOOST_REQUIRE(got);
  BOOST_TEST(got->content == "mhm");
  BOOST_TEST(got->user_id == "u1");
  BOOST_TEST(got->timestamp == "t0");
  BOOST_TEST(context->messages().empty());
  bool passed = false;
  for (auto& d : result.down) passed |= is<UserBackchannelFrame>(d);
  BOOST_TEST(passed);
}

BOOST_AUTO_TEST_CASE(assistant_backchannel_is_reported_once_by_the_segment_to_be_spoken) {
  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair pair(context);
  std::vector<std::string> got;
  pair.assistant()->add_event_handler("on_assistant_backchannel",
                                      [&](AssistantBackchannelMessage m) { got.push_back(m.content); });
  auto spoken = std::make_shared<AggregatedTextFrame>("Mm-hmm.", TextType::BACKCHANNEL);
  spoken->will_be_spoken = true;
  auto tts = std::make_shared<TTSTextFrame>();  // the same words again, after the TTS spoke them
  tts->text = "Mm-hmm.";
  tts->text_type = TextType::BACKCHANNEL;
  tts->will_be_spoken = true;
  auto unspoken = std::make_shared<AggregatedTextFrame>("Yeah.", TextType::BACKCHANNEL);
  auto sentence = std::make_shared<AggregatedTextFrame>("Hello.", TextType::SENTENCE);
  sentence->will_be_spoken = true;
  run_sync(run_test(pair.assistant(), {.frames_to_send = {spoken, tts, unspoken, sentence}}));
  BOOST_TEST(got == std::vector<std::string>{"Mm-hmm."}, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(function_call_round_trip) {
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Weather?"}}});
  LLMContextAggregatorPair pair(context);
  auto llm = std::make_shared<MockLLMService>(true);
  std::string city;
  llm->register_function("get_weather", [&](FunctionCallParams& p) -> Awaitable<void> {
    city = std::string(p.arguments.at("city").as_string());
    co_await p.result_callback(json::object{{"temp", 20}}, std::nullopt);
  });
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.user(), llm, pair.assistant()});
  run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<LLMRunFrame>(), std::make_shared<SleepFrame>(0.3)}}));

  BOOST_TEST(city == "Paris");
  BOOST_TEST(llm->inferences == 2);
  // user, assistant tool_calls, tool result, assistant text
  BOOST_REQUIRE_EQUAL(context->messages().size(), 4u);
  auto& call = context->messages()[1].as_object();
  BOOST_TEST(call.at("tool_calls").as_array()[0].as_object().at("id").as_string() == "call_1");
  auto& tool = context->messages()[2].as_object();
  BOOST_TEST(tool.at("role").as_string() == "tool");
  BOOST_TEST(tool.at("content").as_string() == R"({"temp":20})");
  BOOST_TEST(context->messages()[3].as_object().at("content").as_string() == "Hi there.");
}

BOOST_AUTO_TEST_CASE(function_call_errors_report_failure) {
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Weather?"}}});
  LLMContextAggregatorPair pair(context);
  auto llm = std::make_shared<MockLLMService>(true);
  llm->register_function("get_weather", [](FunctionCallParams&) -> Awaitable<void> {
    throw std::runtime_error("api down");
    co_return;
  });
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.user(), llm, pair.assistant()});
  auto result = run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<LLMRunFrame>(), std::make_shared<SleepFrame>(0.3)}}));
  auto& tool = context->messages()[2].as_object();
  BOOST_TEST(std::string(tool.at("content").as_string()).find("failed") != std::string::npos);
  bool saw_error = false;
  for (auto& f : result.up) saw_error |= is<ErrorFrame>(f);
  BOOST_TEST(saw_error);
}

BOOST_AUTO_TEST_CASE(a_kept_result_callback_does_nothing_once_the_service_is_gone) {
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Weather?"}}});
  LLMContextAggregatorPair pair(context);
  auto llm = std::make_shared<MockLLMService>(true);
  FunctionCallResultCallback kept;
  // An async call: the handler returns at once and keeps the callback to answer later.
  llm->register_function(
      "get_weather", [&](FunctionCallParams& p) -> Awaitable<void> {
        kept = p.result_callback;
        co_return;
      },
      false);
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.user(), llm, pair.assistant()});
  run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<LLMRunFrame>(),
                                                  wait_until_frame([&] { return bool(kept); })}}));
  BOOST_REQUIRE(kept);
  auto messages = context->messages().size();

  BOOST_CHECK_NO_THROW(run_sync(kept(json::object{{"temp", 20}}, std::nullopt)));  // after cleanup
  pipeline.reset();
  llm.reset();
  BOOST_CHECK_NO_THROW(run_sync(kept(json::object{{"temp", 21}}, std::nullopt)));  // after destruction
  BOOST_TEST(context->messages().size() == messages);
}

BOOST_AUTO_TEST_CASE(concatenate_text_parts) {
  BOOST_TEST(concatenate_aggregated_text({{"Hello", false}, {"world", false}}) == "Hello world");
  BOOST_TEST(concatenate_aggregated_text({{"Hel", true}, {"lo ", true}, {"there", true}}) == "Hello there");
  BOOST_TEST(match_endofsentence("Hello there. How") == 12u);
  BOOST_TEST(match_endofsentence("Dr. Smith is here") == 0u);
  BOOST_TEST(match_endofsentence("It costs 3.50 dollars.") == 22u);
  BOOST_TEST(match_endofsentence("no end") == 0u);
}

BOOST_AUTO_TEST_SUITE_END()

#include "pipecat/services/anthropic/llm.hpp"

BOOST_AUTO_TEST_SUITE(anthropic_adapter)

BOOST_AUTO_TEST_CASE(converts_context_to_messages_api) {
  json::array messages{
      json::object{{"role", "system"}, {"content", "Be brief."}},
      json::object{{"role", "user"}, {"content", "Weather in Paris and Rome?"}},
      json::object{{"role", "assistant"},
                   {"tool_calls", json::array{json::object{{"id", "t1"}, {"type", "function"},
                                                           {"function", json::object{{"name", "w"}, {"arguments", R"({"c":"Paris"})"}}}},
                                              json::object{{"id", "t2"}, {"type", "function"},
                                                           {"function", json::object{{"name", "w"}, {"arguments", R"({"c":"Rome"})"}}}}}}},
      json::object{{"role", "tool"}, {"content", "sunny"}, {"tool_call_id", "t1"}},
      json::object{{"role", "tool"}, {"content", "rain"}, {"tool_call_id", "t2"}}};
  LLMContext ctx(messages);
  AnthropicLLMAdapter adapter;
  adapter.store_thinking({"t1", "t2"}, json::array{json::object{{"type", "thinking"}, {"thinking", ""}, {"signature", "sig"}}});
  auto p = adapter.get_llm_invocation_params(ctx, std::nullopt);
  BOOST_TEST(*p.system_instruction == "Be brief.");
  BOOST_REQUIRE_EQUAL(p.messages.size(), 3u);
  auto& assistant = p.messages[1].as_object().at("content").as_array();
  BOOST_TEST(assistant[0].as_object().at("type").as_string() == "thinking");
  BOOST_TEST(assistant[1].as_object().at("input").as_object().at("c").as_string() == "Paris");
  // Both results in one user message.
  BOOST_TEST(p.messages[2].as_object().at("content").as_array().size() == 2u);
}

BOOST_AUTO_TEST_CASE(request_drops_sampling_parameters) {
  AnthropicLLMService llm({.api_key = "x", .settings = json::object{{"temperature", 0.2}}});
  LLMContext ctx(json::array{json::object{{"role", "user"}, {"content", "hi"}}});
  auto req = llm.build_request(ctx, true);
  BOOST_TEST(!req.contains("temperature"));
  BOOST_TEST(req.at("model").as_string() == "claude-opus-5-5");
  BOOST_TEST(req.at("output_config").as_object().at("effort").as_string() == "low");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(sequential_calls)

class SequentialMockLLM : public LLMService {
 public:
  SequentialMockLLM()
      : LLMService(json::object{}, {.run_in_parallel = false}, std::make_unique<OpenAILLMAdapter>(), "SequentialMockLLM") {}

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    std::vector<FunctionCallFromLLM> calls{{"slow", "c1", json::object{}, context}, {"slow", "c2", json::object{}, context}};
    co_await run_function_calls(std::move(calls));
  }
};

BOOST_AUTO_TEST_CASE(interruption_cancels_running_sequential_call) {
  auto llm = std::make_shared<SequentialMockLLM>();
  int finished = 0;
  llm->register_function("slow", [&](FunctionCallParams& p) -> Awaitable<void> {
    co_await sleep(Seconds(5));
    ++finished;
    co_await p.result_callback(json::object{}, std::nullopt);
  });
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "go"}}});
  auto start = std::chrono::steady_clock::now();
  auto result = run_sync(run_test(llm, {.frames_to_send = {std::make_shared<LLMContextFrame>(context),
                                                           std::make_shared<SleepFrame>(0.1),
                                                           std::make_shared<InterruptionFrame>(),
                                                           std::make_shared<SleepFrame>(0.1)}}));
  BOOST_TEST(finished == 0);
  bool cancelled = false;
  for (auto& f : result.down) cancelled |= is<FunctionCallCancelFrame>(f);
  BOOST_TEST(cancelled);
  BOOST_TEST((std::chrono::steady_clock::now() - start < std::chrono::seconds(3)));
}

BOOST_AUTO_TEST_SUITE_END()
