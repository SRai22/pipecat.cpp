// Live checks of the cancel tool and the wait-reassurance silent mark against a real model.
// Skipped unless OPENAI_API_KEY and OPENAI_MODEL are set in the environment.
#include <boost/test/unit_test.hpp>
#include <cstdlib>

#include "pipecat/services/openai/llm.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/turns/wait_reassurance.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

std::shared_ptr<OpenAILLMService> make_llm() {
  OpenAILLMOptions o;
  o.api_key = env("OPENAI_API_KEY");
  o.model = env("OPENAI_MODEL");
  // Reasoning models refuse function tools on chat completions unless reasoning is off.
  o.settings = json::object{{"reasoning_effort", "none"}};
  return std::make_shared<OpenAILLMService>(o);
}

bool configured() {
  if (!env("OPENAI_API_KEY").empty() && !env("OPENAI_MODEL").empty()) return true;
  BOOST_TEST_MESSAGE("OPENAI_API_KEY / OPENAI_MODEL not set; live test skipped");
  return false;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(live_openai)

BOOST_AUTO_TEST_CASE(model_calls_the_cancel_tool_for_a_running_async_call) {
  if (!configured()) return;
  auto llm = make_llm();
  FunctionSchema slow;
  slow.name = "write_report";
  slow.description = "Write a long report on a topic. Runs in the background.";
  slow.properties = json::object{{"topic", json::object{{"type", "string"}}}};
  slow.required = {"topic"};
  slow.cancel_on_interruption = false;
  slow.cancellable_by_llm = true;
  auto second = std::make_shared<LLMContext>();
  // Weak: the context holds the tools, which hold this handler.
  slow.handler = [weak = std::weak_ptr<LLMContext>(second)](FunctionCallParams& p) -> Awaitable<void> {
    auto second = weak.lock();
    if (!second) co_return;
    // The second context is written as if this call had the id the model gave it.
    auto text = json::serialize(second->messages());
    for (size_t at = 0; (at = text.find("call_1", at)) != std::string::npos; at += p.tool_call_id.size())
      text.replace(at, 6, p.tool_call_id);
    second->set_messages(json::parse(text).as_array());
    co_await sleep(Seconds(60));
  };
  auto tools = std::make_shared<ToolsSchema>(std::vector<FunctionSchema>{slow});

  auto first = std::make_shared<LLMContext>(
      json::array{json::object{{"role", "user"}, {"content", "Please write a report on tulips."}}}, tools);
  // The conversation after the call started: the started message stands in for the result.
  second->set_tools(tools);
  second->set_messages(
      json::array{
          json::object{{"role", "user"}, {"content", "Please write a report on tulips."}},
          json::object{{"role", "assistant"},
                       {"tool_calls", json::array{json::object{
                                          {"id", "call_1"},
                                          {"type", "function"},
                                          {"function", json::object{{"name", "write_report"},
                                                                    {"arguments", "{\"topic\":\"tulips\"}"}}}}}}},
          json::object{{"role", "tool"},
                       {"tool_call_id", "call_1"},
                       {"content", "{\"status\":\"running\",\"tool_call_id\":\"call_1\"}"}},
          json::object{{"role", "assistant"}, {"content", "I've started the report on tulips."}},
          json::object{{"role", "user"}, {"content", "Actually, forget it. I don't want that report anymore."}}});

  auto r = run_sync(run_test(llm, {.frames_to_send = {std::make_shared<LLMContextFrame>(first),
                                                      std::make_shared<SleepFrame>(8.0),
                                                      std::make_shared<LLMContextFrame>(second),
                                                      std::make_shared<SleepFrame>(10.0)}}));
  bool started = false, cancelled = false;
  for (auto& f : r.down) {
    if (auto* p = frame_cast<FunctionCallInProgressFrame>(f); p && p->function_name == "write_report") started = true;
    if (is<FunctionCallCancelFrame>(f)) cancelled = true;
    if (auto* p = frame_cast<FunctionCallInProgressFrame>(f)) BOOST_TEST_MESSAGE("called " << p->function_name);
    if (auto* t = frame_cast<LLMTextFrame>(f)) BOOST_TEST_MESSAGE("text: " << t->text);
    if (auto* res = frame_cast<FunctionCallResultFrame>(f))
      BOOST_TEST_MESSAGE("result " << res->function_name << ": " << json::serialize(res->result));
  }
  BOOST_CHECK(started);
  BOOST_CHECK(cancelled);
}

BOOST_AUTO_TEST_CASE(model_answers_the_waiting_prompt_with_a_remark_or_the_mark) {
  if (!configured()) return;
  auto llm = make_llm();
  llm->add_extension(std::make_shared<WaitReassuranceLLMExtension>());
  auto context = std::make_shared<LLMContext>(json::array{
      json::object{{"role", "user"}, {"content", "Please research tulip prices and tell me when you are done."}},
      json::object{{"role", "assistant"}, {"content", "Sure, I'm on it."}},
      json::object{{"role", "developer"},
                   {"content", "The user is waiting on background work you started on their behalf, and nothing has "
                               "been said for about 10 seconds. Reassure them, if needed, that the work is still "
                               "underway."}}});
  auto r = run_sync(
      run_test(llm, {.frames_to_send = {std::make_shared<LLMContextFrame>(context), std::make_shared<SleepFrame>(10.0)}}));
  std::string spoken;
  bool silent = false;
  for (auto& f : r.down) {
    if (auto* t = frame_cast<LLMTextFrame>(f)) spoken += t->text;
    if (auto* m = frame_cast<LLMMarkerResponseFrame>(f)) silent = silent || m->kind == "silent";
  }
  BOOST_TEST_MESSAGE("spoken: [" << spoken << "] silent: " << silent);
  BOOST_CHECK(silent != !spoken.empty());
  BOOST_CHECK(spoken.find(WAIT_REASSURANCE_SILENT_MARK) == std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
