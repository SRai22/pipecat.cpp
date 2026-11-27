// The model cases need PIPECAT_TEST_LLAMA_MODEL, a GGUF chat model that can call tools; they are skipped without it.
#include <boost/test/unit_test.hpp>

#include <cstdlib>
#include <string>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llamacpp/llm.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;
namespace utf = boost::unit_test;

namespace {

const char* model_path() { return std::getenv("PIPECAT_TEST_LLAMA_MODEL"); }

boost::test_tools::assertion_result have_model(utf::test_unit_id) { return model_path() != nullptr; }

std::shared_ptr<LlamaCppModel> model() {
  static auto loaded = LlamaCppModel::load(model_path());
  return loaded;
}

std::shared_ptr<LlamaCppLLMService> service(int max_tokens) {
  return std::make_shared<LlamaCppLLMService>(LlamaCppLLMOptions{
      .model = model(), .settings = {{"temperature", 0}, {"seed", 1}, {"max_tokens", max_tokens}}});
}

LLMContextPtr asking(const std::string& question, std::shared_ptr<ToolsSchema> tools = nullptr) {
  auto context = std::make_shared<LLMContext>(json::array{}, std::move(tools));
  context->add_message({{"role", "user"}, {"content", question}});
  return context;
}

struct Reply {
  std::string text;
  size_t chunks = 0, ended = 0, errors = 0;
};

Reply reply_in(const RunTestResult& result) {
  Reply reply;
  for (auto& f : result.down) {
    if (auto* t = frame_cast<LLMTextFrame>(f)) {
      reply.text += t->text;
      ++reply.chunks;
    }
    if (frame_cast<LLMFullResponseEndFrame>(f)) ++reply.ended;
  }
  for (auto& f : result.up)
    if (frame_cast<ErrorFrame>(f)) ++reply.errors;
  return reply;
}

Awaitable<Reply> answer(std::shared_ptr<LlamaCppLLMService> llm, LLMContextPtr context) {
  RunTestOptions options;
  options.frames_to_send.push_back(std::make_shared<LLMContextFrame>(context));
  options.frames_to_send.push_back(wait_until_frame(
      [](const RunTestResult& r) { return reply_in(r).ended > 0; }, 120));
  co_return reply_in(co_await run_test(llm, std::move(options)));
}

}  // namespace

BOOST_AUTO_TEST_SUITE(llamacpp_llm)

BOOST_AUTO_TEST_CASE(a_missing_model_file_is_an_error) {
  BOOST_CHECK_THROW(LlamaCppModel::load("/no/such/model.gguf"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(streams_an_answer_twice_on_one_service, *utf::precondition(have_model)) {
  auto llm = service(40);
  // The second turn reuses the first one's cached prompt.
  for (int turn = 0; turn < 2; ++turn) {
    auto reply = run_sync(answer(llm, asking("What is the capital of France?")));
    BOOST_CHECK_EQUAL(reply.errors, 0u);
    BOOST_CHECK_GT(reply.chunks, 1u);
    BOOST_CHECK_MESSAGE(reply.text.find("Paris") != std::string::npos, reply.text);
  }
}

BOOST_AUTO_TEST_CASE(calls_a_tool_and_answers_with_its_result, *utf::precondition(have_model)) {
  auto llm = service(80);
  std::string city;
  llm->register_function("get_weather", [&city](FunctionCallParams& p) -> Awaitable<void> {
    city = std::string(p.arguments.at("city").as_string());
    co_await p.result_callback(json::object{{"temperature_c", 31}}, std::nullopt);
  });
  FunctionSchema weather{.name = "get_weather", .description = "Get the current weather in a city.",
                         .properties = {{"city", json::object{{"type", "string"}}}}, .required = {"city"}};
  auto context = asking("What is the weather in Paris right now?",
                        std::make_shared<ToolsSchema>(std::vector{weather}));
  LLMContextAggregatorPair aggregators(context);
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{llm, aggregators.assistant()});
  RunTestOptions options;
  options.frames_to_send.push_back(std::make_shared<LLMContextFrame>(context));
  options.frames_to_send.push_back(wait_until_frame(
      [&context] {
        auto messages = context->get_messages();
        return !messages.empty() && messages.back().as_object().at("role") == "assistant" &&
               messages.back().as_object().if_contains("tool_calls") == nullptr;
      },
      120));
  run_sync(run_test(pipeline, std::move(options)));

  BOOST_CHECK_EQUAL(city, "Paris");
  auto messages = context->get_messages();
  auto said = json::serialize(messages.back());
  BOOST_CHECK_MESSAGE(said.find("31") != std::string::npos, said);
}

BOOST_AUTO_TEST_CASE(an_interruption_stops_generation_and_the_service_keeps_working, *utf::precondition(have_model)) {
  auto llm = service(400);
  RunTestOptions options;
  options.frames_to_send.push_back(
      std::make_shared<LLMContextFrame>(asking("Write a long story about a lighthouse, at least twenty sentences.")));
  options.frames_to_send.push_back(
      wait_until_frame([](const RunTestResult& r) { return reply_in(r).chunks >= 5; }, 120));
  options.frames_to_send.push_back(std::make_shared<InterruptionFrame>());
  options.frames_to_send.push_back(std::make_shared<SleepFrame>(1.0));
  options.frames_to_send.push_back(std::make_shared<LLMContextFrame>(asking("What is the capital of France?")));
  options.frames_to_send.push_back(
      wait_until_frame([](const RunTestResult& r) { return reply_in(r).ended > 0; }, 120));
  auto reply = reply_in(run_sync(run_test(llm, std::move(options))));

  BOOST_CHECK_EQUAL(reply.errors, 0u);
  BOOST_CHECK_EQUAL(reply.ended, 1u);  // Only the second response finished.
  BOOST_CHECK_MESSAGE(reply.text.find("Paris") != std::string::npos, reply.text);
  BOOST_CHECK_LT(reply.chunks, 200u);
}

BOOST_AUTO_TEST_CASE(a_prompt_longer_than_the_context_is_an_error, *utf::precondition(have_model)) {
  auto llm = std::make_shared<LlamaCppLLMService>(LlamaCppLLMOptions{.model = model(), .context_size = 32});
  RunTestOptions options;
  std::string long_question;
  for (int i = 0; i < 50; ++i) long_question += "lighthouse ";
  options.frames_to_send.push_back(std::make_shared<LLMContextFrame>(asking(long_question)));
  options.frames_to_send.push_back(
      wait_until_frame([](const RunTestResult& r) { return reply_in(r).ended > 0; }, 120));
  auto reply = reply_in(run_sync(run_test(llm, std::move(options))));
  BOOST_CHECK_EQUAL(reply.errors, 1u);
  BOOST_CHECK_EQUAL(reply.chunks, 0u);
}

BOOST_AUTO_TEST_CASE(run_inference_answers_outside_the_pipeline, *utf::precondition(have_model)) {
  auto llm = service(20);
  auto context = asking("What is the capital of France?");
  auto text = run_sync(llm->run_inference(*context));
  BOOST_REQUIRE(text.has_value());
  BOOST_CHECK_MESSAGE(text->find("Paris") != std::string::npos, *text);
}

BOOST_AUTO_TEST_SUITE_END()
