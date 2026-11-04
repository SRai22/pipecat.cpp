#include <boost/test/unit_test.hpp>

#include <cctype>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/services/google/llm.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/errors.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

json::object test_schema() {
  return json::object{{"type", "object"},
                      {"properties", json::object{{"answer", json::object{{"type", "string"}}}}},
                      {"required", json::array{"answer"}}};
}

LLMContext make_context() {
  return LLMContext(json::array{json::object{{"role", "user"}, {"content", "What is two plus two?"}}});
}

MockHttpResponse json_response(const std::string& body) {
  MockHttpResponse r;
  r.body = body;
  return r;
}

std::string header_value(const Headers& headers, const std::string& name) {
  for (auto& [k, v] : headers) {
    std::string lower = k;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == name) return v;
  }
  return {};
}

// --- Gemini -----------------------------------------------------------------------------------

std::shared_ptr<GeminiLLMService> make_gemini(const MockHttpServer& server, json::object settings = {}) {
  GeminiLLMOptions options;
  options.api_key = "gem-key";
  options.base_url = server.url("/v1beta");
  options.model = "gemini-test";
  options.thinking_level = "low";
  options.settings = std::move(settings);
  return std::make_shared<GeminiLLMService>(std::move(options));
}

const char* GEMINI_OK = R"({
  "candidates": [{"content": {"role": "model", "parts": [{"text": "{\"answer\":\"four\"}"}]}, "finishReason": "STOP"}],
  "usageMetadata": {"promptTokenCount": 11, "candidatesTokenCount": 5, "thoughtsTokenCount": 7, "totalTokenCount": 23}
})";

struct GeminiCall {
  StructuredInferenceResult result;
  MockHttpRequest request;
};

Awaitable<GeminiCall> gemini_call(MockHttpResponse response, InferenceOptions options, json::object settings) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpServer server(ex, std::move(response));
  auto llm = make_gemini(server, std::move(settings));
  auto context = make_context();
  GeminiCall out;
  out.result = co_await llm->run_structured_inference(context, std::move(options));
  out.request = server.requests().at(0);
  co_return out;
}

/// Runs a call that is expected to fail and returns what the exception says (HttpError status or -1).
struct Failure {
  int status = 0;
  std::string message;
};

Awaitable<Failure> gemini_failure(MockHttpResponse response, InferenceOptions options) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpServer server(ex, std::move(response));
  auto llm = make_gemini(server);
  auto context = make_context();
  std::exception_ptr error;
  try {
    co_await llm->run_structured_inference(context, std::move(options));
  } catch (...) {
    error = std::current_exception();
  }
  Failure out{0, "no error"};
  if (error) {
    try {
      std::rethrow_exception(error);
    } catch (const HttpError& e) {
      out = {e.status(), e.what()};
    } catch (const std::exception& e) {
      out = {-1, e.what()};
    }
  }
  co_return out;
}

InferenceOptions with_schema() {
  InferenceOptions o;
  o.response_schema = test_schema();
  return o;
}

// --- OpenAI -----------------------------------------------------------------------------------

std::shared_ptr<OpenAILLMService> make_openai(const MockHttpServer& server) {
  OpenAILLMOptions options;
  options.api_key = "oa-key";
  options.base_url = server.url("/v1");
  options.model = "gpt-test";
  options.settings = json::object{{"reasoning_effort", "none"}};
  return std::make_shared<OpenAILLMService>(std::move(options));
}

const char* OPENAI_OK = R"({
  "choices": [{"index": 0, "message": {"role": "assistant", "content": "{\"answer\":\"four\"}"}}],
  "usage": {"prompt_tokens": 9, "completion_tokens": 6, "total_tokens": 15,
            "completion_tokens_details": {"reasoning_tokens": 2}}
})";

struct OpenAICall {
  StructuredInferenceResult result;
  MockHttpRequest request;
};

Awaitable<OpenAICall> openai_call(MockHttpResponse response, InferenceOptions options) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpServer server(ex, std::move(response));
  auto llm = make_openai(server);
  auto context = make_context();
  OpenAICall out;
  out.result = co_await llm->run_structured_inference(context, std::move(options));
  out.request = server.requests().at(0);
  co_return out;
}

Awaitable<Failure> openai_failure(MockHttpResponse response, InferenceOptions options) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpServer server(ex, std::move(response));
  auto llm = make_openai(server);
  auto context = make_context();
  std::exception_ptr error;
  try {
    co_await llm->run_structured_inference(context, std::move(options));
  } catch (...) {
    error = std::current_exception();
  }
  Failure out{0, "no error"};
  if (error) {
    try {
      std::rethrow_exception(error);
    } catch (const HttpError& e) {
      out = {e.status(), e.what()};
    } catch (const std::exception& e) {
      out = {-1, e.what()};
    }
  }
  co_return out;
}

/// Two structured calls at once against a server that answers each after `delay`; returns how long
/// both took and how many succeeded.
struct Concurrent {
  double elapsed_secs = 0;
  int succeeded = 0;
};

Awaitable<Concurrent> two_gemini_calls_at_once(double delay_secs) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpResponse slow = json_response(GEMINI_OK);
  slow.delay_secs = delay_secs;
  MockHttpServer server(ex, slow);
  auto llm = make_gemini(server);
  auto state = std::make_shared<Concurrent>();
  auto done = std::make_shared<Event>();
  auto remaining = std::make_shared<int>(2);
  auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 2; ++i) {
    auto one = [](std::shared_ptr<GeminiLLMService> service, std::shared_ptr<Concurrent> s, std::shared_ptr<Event> d,
                  std::shared_ptr<int> left) -> Awaitable<void> {
      auto context = make_context();
      try {
        auto r = co_await service->run_structured_inference(context, with_schema());
        if (r.parsed.is_object()) ++s->succeeded;
      } catch (...) {
      }
      if (--*left == 0) d->set();
    };
    asio::co_spawn(ex, one(llm, state, done, remaining), asio::detached);
  }
  co_await done->wait();
  state->elapsed_secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  co_return *state;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(structured_inference_gemini)

BOOST_AUTO_TEST_CASE(request_carries_the_schema_thinking_system_instruction_and_extra_settings) {
  auto options = with_schema();
  options.system_instruction = "Answer briefly.";
  options.max_tokens = 64;
  auto call = run_sync(gemini_call(json_response(GEMINI_OK), options, json::object{{"serviceTier", "priority"}}));
  auto& req = call.request;
  BOOST_TEST(req.method == "POST");
  BOOST_TEST(req.target == "/v1beta/models/gemini-test:generateContent");
  BOOST_TEST(req.header("x-goog-api-key") == "gem-key");
  auto body = json::parse(req.body).as_object();
  BOOST_TEST(body.at("serviceTier").as_string() == "priority");  // extra top-level field passes through
  BOOST_TEST(body.at("contents").as_array().size() == 1u);
  BOOST_TEST(body.at("systemInstruction").as_object().at("parts").as_array()[0].as_object().at("text").as_string() ==
             "Answer briefly.");
  auto& cfg = body.at("generationConfig").as_object();
  BOOST_TEST(cfg.at("responseMimeType").as_string() == "application/json");
  BOOST_TEST((cfg.at("responseJsonSchema") == json::value(test_schema())));
  BOOST_TEST(cfg.at("thinkingConfig").as_object().at("thinkingLevel").as_string() == "low");
  BOOST_TEST(cfg.at("maxOutputTokens").as_int64() == 64);
}

BOOST_AUTO_TEST_CASE(a_response_gives_parsed_json_usage_with_thoughts_and_the_headers_unmodified) {
  auto response = json_response(GEMINI_OK);
  response.headers.emplace_back("x-gemini-service-tier", "standard");
  auto call = run_sync(gemini_call(response, with_schema(), {}));
  auto& r = call.result;
  BOOST_REQUIRE(r.parsed.is_object());
  BOOST_TEST(r.parsed.as_object().at("answer").as_string() == "four");
  BOOST_TEST(r.text == R"({"answer":"four"})");
  BOOST_TEST(r.usage.prompt_tokens == 11);
  BOOST_TEST(r.usage.completion_tokens == 12);  // 5 candidates + 7 thoughts
  BOOST_REQUIRE(r.usage.reasoning_tokens.has_value());
  BOOST_TEST(*r.usage.reasoning_tokens == 7);
  BOOST_TEST(r.usage.total_tokens == 23);
  BOOST_TEST(header_value(r.headers, "x-gemini-service-tier") == "standard");
}

BOOST_AUTO_TEST_CASE(tool_use_prompt_tokens_count_as_prompt_tokens) {
  json::object part{{"text", json::serialize(json::object{{"answer", "four"}})}};
  json::object candidate{{"content", json::object{{"parts", json::array{part}}}}, {"finishReason", "STOP"}};
  json::object usage{{"promptTokenCount", 11}, {"toolUsePromptTokenCount", 3}, {"candidatesTokenCount", 5}};
  json::object body{{"candidates", json::array{candidate}}, {"usageMetadata", usage}};
  auto call = run_sync(gemini_call(json_response(json::serialize(body)), with_schema(), {}));
  BOOST_TEST(call.result.usage.prompt_tokens == 14);
  BOOST_TEST(call.result.usage.completion_tokens == 5);
  BOOST_TEST(call.result.usage.total_tokens == 19);
}

BOOST_AUTO_TEST_CASE(a_request_without_a_schema_asks_for_no_json_output) {
  GeminiLLMOptions options;
  options.api_key = "k";
  GeminiLLMService llm(std::move(options));
  auto context = make_context();
  auto body = llm.build_request(context);
  auto* cfg = body.if_contains("generationConfig");
  BOOST_TEST((cfg == nullptr || !cfg->as_object().contains("responseMimeType")));
  BOOST_TEST((cfg == nullptr || !cfg->as_object().contains("responseJsonSchema")));
}

BOOST_AUTO_TEST_CASE(failures_are_reported_with_their_cause) {
  auto http = run_sync(gemini_failure(MockHttpResponse{.status = 400, .body = "bad schema"}, with_schema()));
  BOOST_TEST(http.status == 400);
  BOOST_TEST(http.message.find("bad schema") != std::string::npos);

  auto no_text = run_sync(gemini_failure(
      json_response(R"({"candidates":[{"finishReason":"SAFETY"}],"promptFeedback":{"blockReason":"OTHER"}})"),
      with_schema()));
  BOOST_TEST(no_text.status == -1);
  BOOST_TEST(no_text.message.find("no text") != std::string::npos);
  BOOST_TEST(no_text.message.find("OTHER") != std::string::npos);
  BOOST_TEST(no_text.message.find("SAFETY") != std::string::npos);

  auto not_json = run_sync(gemini_failure(
      json_response(R"({"candidates":[{"content":{"parts":[{"text":"not json"}]},"finishReason":"STOP"}]})"),
      with_schema()));
  BOOST_TEST(not_json.status == -1);
  BOOST_TEST(not_json.message.find("not valid JSON") != std::string::npos);

  auto no_schema = run_sync(gemini_failure(json_response(GEMINI_OK), InferenceOptions{}));
  BOOST_TEST(no_schema.status == -1);
  BOOST_TEST(no_schema.message.find("response_schema") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(a_slow_response_times_out) {
  auto slow = json_response(GEMINI_OK);
  slow.delay_secs = 1.0;
  auto options = with_schema();
  options.timeout_secs = 0.2;
  auto timed_out = run_sync(gemini_failure(slow, options));
  BOOST_TEST(timed_out.status == -1);
  BOOST_TEST(timed_out.message.find("timed out") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(two_calls_at_once_overlap_and_both_complete) {
  auto result = run_sync(two_gemini_calls_at_once(0.6));
  BOOST_TEST(result.succeeded == 2);
  BOOST_TEST(result.elapsed_secs < 1.0);  // one after the other would take at least 1.2
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(structured_inference_openai)

BOOST_AUTO_TEST_CASE(request_carries_a_strict_json_schema_the_settings_and_no_streaming) {
  auto options = with_schema();
  options.response_schema_name = "answer_format";
  options.system_instruction = "Answer briefly.";
  auto call = run_sync(openai_call(json_response(OPENAI_OK), options));
  auto& req = call.request;
  BOOST_TEST(req.method == "POST");
  BOOST_TEST(req.target == "/v1/chat/completions");
  BOOST_TEST(req.header("authorization") == "Bearer oa-key");
  auto body = json::parse(req.body).as_object();
  BOOST_TEST(body.at("model").as_string() == "gpt-test");
  BOOST_TEST(body.at("stream").as_bool() == false);
  BOOST_TEST(!body.contains("stream_options"));
  BOOST_TEST(body.at("reasoning_effort").as_string() == "none");
  auto& format = body.at("response_format").as_object();
  BOOST_TEST(format.at("type").as_string() == "json_schema");
  auto& schema = format.at("json_schema").as_object();
  BOOST_TEST(schema.at("name").as_string() == "answer_format");
  BOOST_TEST(schema.at("strict").as_bool());
  BOOST_TEST((schema.at("schema") == json::value(test_schema())));
  BOOST_TEST(!body.at("messages").as_array().empty());
}

BOOST_AUTO_TEST_CASE(a_response_gives_parsed_json_usage_with_reasoning_tokens_and_the_headers) {
  auto response = json_response(OPENAI_OK);
  response.headers.emplace_back("x-request-id", "req_1");
  auto call = run_sync(openai_call(response, with_schema()));
  auto& r = call.result;
  BOOST_REQUIRE(r.parsed.is_object());
  BOOST_TEST(r.parsed.as_object().at("answer").as_string() == "four");
  BOOST_TEST(r.usage.prompt_tokens == 9);
  BOOST_TEST(r.usage.completion_tokens == 6);
  BOOST_REQUIRE(r.usage.reasoning_tokens.has_value());
  BOOST_TEST(*r.usage.reasoning_tokens == 2);
  BOOST_TEST(header_value(r.headers, "x-request-id") == "req_1");
}

BOOST_AUTO_TEST_CASE(failures_are_reported_with_their_cause) {
  auto http = run_sync(openai_failure(MockHttpResponse{.status = 500, .body = "upstream down"}, with_schema()));
  BOOST_TEST(http.status == 500);
  BOOST_TEST(http.message.find("upstream down") != std::string::npos);

  auto refusal = run_sync(openai_failure(
      json_response(R"({"choices":[{"message":{"role":"assistant","content":null,"refusal":"I cannot"}}]})"),
      with_schema()));
  BOOST_TEST(refusal.status == -1);
  BOOST_TEST(refusal.message.find("refused") != std::string::npos);

  auto not_json = run_sync(openai_failure(
      json_response(R"({"choices":[{"message":{"role":"assistant","content":"plain words"}}]})"), with_schema()));
  BOOST_TEST(not_json.status == -1);
  BOOST_TEST(not_json.message.find("not valid JSON") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(a_slow_response_times_out_when_a_timeout_is_given) {
  auto slow = json_response(OPENAI_OK);
  slow.delay_secs = 1.0;
  auto options = with_schema();
  options.timeout_secs = 0.2;
  auto timed_out = run_sync(openai_failure(slow, options));
  BOOST_TEST(timed_out.status == -1);
  BOOST_TEST(timed_out.message.find("timed out") != std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
