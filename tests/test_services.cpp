#include <boost/test/unit_test.hpp>

#include "pipecat/services/elevenlabs/stt.hpp"
#include "pipecat/services/google/llm.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

BOOST_AUTO_TEST_SUITE(gemini_adapter)

BOOST_AUTO_TEST_CASE(converts_context_to_contents) {
  json::array messages{
      json::object{{"role", "system"}, {"content", "Be brief."}},
      json::object{{"role", "user"}, {"content", "Weather in Paris and Rome?"}},
      json::object{{"role", "assistant"},
                   {"tool_calls", json::array{json::object{{"id", "t1"}, {"type", "function"},
                                                           {"function", json::object{{"name", "w"}, {"arguments", R"({"c":"Paris"})"}}}},
                                              json::object{{"id", "t2"}, {"type", "function"},
                                                           {"function", json::object{{"name", "w"}, {"arguments", R"({"c":"Rome"})"}}}}}}},
      json::object{{"role", "tool"}, {"content", "sunny"}, {"tool_call_id", "t1"}},
      json::object{{"role", "tool"}, {"content", R"({"t":3})"}, {"tool_call_id", "t2"}}};
  LLMContext ctx(messages);
  GeminiLLMAdapter adapter;
  adapter.store_thought_signature("t1", "sig");
  auto p = adapter.get_llm_invocation_params(ctx, std::nullopt);
  BOOST_TEST(*p.system_instruction == "Be brief.");
  BOOST_REQUIRE_EQUAL(p.messages.size(), 3u);
  auto& model = p.messages[1].as_object();
  BOOST_TEST(model.at("role").as_string() == "model");
  auto& calls = model.at("parts").as_array();
  BOOST_TEST(calls[0].as_object().at("thoughtSignature").as_string() == "sig");
  BOOST_TEST(calls[1].as_object().at("functionCall").as_object().at("args").as_object().at("c").as_string() == "Rome");
  // Both results share one user turn; a plain string result is wrapped.
  auto& results = p.messages[2].as_object().at("parts").as_array();
  BOOST_REQUIRE_EQUAL(results.size(), 2u);
  auto& r1 = results[0].as_object().at("functionResponse").as_object();
  BOOST_TEST(r1.at("name").as_string() == "w");
  BOOST_TEST(r1.at("response").as_object().at("value").as_string() == "sunny");
  BOOST_TEST(results[1].as_object().at("functionResponse").as_object().at("response").as_object().at("t").as_int64() == 3);
}

BOOST_AUTO_TEST_CASE(model_turn_last_gets_a_user_turn) {
  LLMContext ctx(json::array{json::object{{"role", "assistant"}, {"content", "hello"}}});
  GeminiLLMAdapter adapter;
  auto p = adapter.get_llm_invocation_params(ctx, std::nullopt);
  BOOST_REQUIRE_EQUAL(p.messages.size(), 2u);
  BOOST_TEST(p.messages[1].as_object().at("role").as_string() == "user");
}

BOOST_AUTO_TEST_CASE(tool_schema_is_trimmed_to_gemini_subset) {
  FunctionSchema f;
  f.name = "w";
  f.description = "d";
  f.properties = json::object{{"c", json::object{{"type", json::array{"string", "null"}}, {"x-mcp-header", "h"}}}};
  GeminiLLMAdapter adapter;
  auto tools = adapter.to_provider_tools_format(ToolsSchema({f}));
  auto& c = tools[0].as_object().at("functionDeclarations").as_array()[0].as_object().at("parameters").as_object()
                .at("properties").as_object().at("c").as_object();
  BOOST_TEST(!c.contains("type"));
  BOOST_TEST(!c.contains("x-mcp-header"));
  BOOST_TEST(c.at("anyOf").as_array().size() == 2u);
}

BOOST_AUTO_TEST_CASE(request_carries_thinking_and_system) {
  GeminiLLMService llm({.api_key = "x", .llm = {.system_instruction = "Sys."}});
  LLMContext ctx(json::array{json::object{{"role", "user"}, {"content", "hi"}}});
  auto req = llm.build_request(ctx);
  BOOST_TEST(req.at("generationConfig").as_object().at("thinkingConfig").as_object().at("thinkingBudget").as_int64() == 0);
  BOOST_TEST(req.contains("systemInstruction"));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(elevenlabs_stt)

BOOST_AUTO_TEST_CASE(url_carries_format_and_commit_strategy) {
  ElevenLabsRealtimeSTTService stt({.api_key = "k", .language = "en", .include_timestamps = true});
  auto url = stt.build_url();
  BOOST_TEST(url.starts_with("wss://api.elevenlabs.io/v1/speech-to-text/realtime?model_id=scribe_v2_realtime"));
  BOOST_TEST(url.find("commit_strategy=manual") != std::string::npos);
  BOOST_TEST(url.find("language_code=en") != std::string::npos);
  BOOST_TEST(url.find("include_timestamps=true") != std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
