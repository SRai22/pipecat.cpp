// AsyncToolLLMExtension (instructions, cancel_<name> tools) and WaitReassuranceLLMExtension.
#include <boost/test/unit_test.hpp>

#include "pipecat/services/async_tool_llm_extension.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/turns/wait_reassurance.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Each context it receives runs the next batch of function calls, or replies with `reply` pieces.
class ScriptedLLM : public LLMService {
 public:
  ScriptedLLM() : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "ScriptedLLM") {}
  std::vector<std::vector<FunctionCallFromLLM>> batches;
  std::vector<std::string> reply;
  std::vector<LLMInvocationParams> seen;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    seen.push_back(invocation_params(*context));
    if (!batches.empty()) {
      auto batch = std::move(batches.front());
      batches.erase(batches.begin());
      for (auto& c : batch) c.context = context;
      co_await run_function_calls(std::move(batch));
      co_return;
    }
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    for (auto& piece : reply) co_await push_llm_text(piece);
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }
};

FramePtr context_frame() {
  return std::make_shared<LLMContextFrame>(
      std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Hi"}}}));
}

FramePtr sleep_frame(double s) { return std::make_shared<SleepFrame>(s); }

FunctionCallFromLLM call(std::string name, std::string id, json::object args = {}) {
  return {std::move(name), std::move(id), std::move(args), nullptr};
}

FunctionCallHandler forever() {
  return [](FunctionCallParams&) -> Awaitable<void> { co_await sleep(Seconds(30)); };
}

bool has_tool(const LLMInvocationParams& p, const std::string& name) {
  for (auto& t : p.tools)
    if (t.as_object().at("function").as_object().at("name").as_string() == name) return true;
  return false;
}

template <typename T>
int count(const RunTestResult& r) {
  int n = 0;
  for (auto& f : r.down) n += is<T>(f);
  return n;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(async_tool_extension)

BOOST_AUTO_TEST_CASE(guidance_only_while_an_async_tool_is_registered) {
  auto llm = std::make_shared<ScriptedLLM>();
  run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  BOOST_CHECK(!llm->seen.at(0).system_instruction);

  auto async_llm = std::make_shared<ScriptedLLM>();
  async_llm->register_function("slow", forever(), false);
  run_sync(run_test(async_llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  auto instruction = async_llm->seen.at(0).system_instruction;
  BOOST_REQUIRE(instruction);
  BOOST_CHECK(instruction->find("ASYNC TOOLS") != std::string::npos);
  BOOST_CHECK(instruction->find("ASYNC TOOL CANCELLATION") == std::string::npos);
  BOOST_CHECK(!has_tool(async_llm->seen.at(0), "cancel_slow"));
}

BOOST_AUTO_TEST_CASE(cancellable_tool_gets_a_cancel_tool_that_stops_the_call) {
  auto llm = std::make_shared<ScriptedLLM>();
  llm->register_function("slow", forever(), false, std::nullopt, true);
  llm->batches = {{call("slow", "c1")}, {call("cancel_slow", "c2")}};
  auto r = run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05), context_frame(),
                                                      sleep_frame(0.1)}}));
  BOOST_CHECK(has_tool(llm->seen.at(0), "cancel_slow"));
  BOOST_CHECK(llm->seen.at(0).system_instruction->find("ASYNC TOOL CANCELLATION") != std::string::npos);
  BOOST_CHECK_EQUAL(count<FunctionCallCancelFrame>(r), 1);
  bool settled = false;
  for (auto& f : r.down)
    if (auto* res = frame_cast<FunctionCallResultFrame>(f); res && res->function_name == "cancel_slow")
      settled = res->result.as_object().at("cancelled") == "c1";
  BOOST_CHECK(settled);
  BOOST_CHECK(llm->running_function_calls().empty());
}

BOOST_AUTO_TEST_CASE(a_tool_that_did_not_opt_in_has_no_cancel_tool) {
  auto llm = std::make_shared<ScriptedLLM>();
  llm->register_function("slow", forever(), false);
  run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  BOOST_CHECK(!has_tool(llm->seen.at(0), "cancel_slow"));
}

BOOST_AUTO_TEST_CASE(several_running_calls_need_a_tool_call_id) {
  auto llm = std::make_shared<ScriptedLLM>();
  llm->register_function("slow", forever(), false, std::nullopt, true);
  llm->batches = {{call("slow", "c1"), call("slow", "c2")},
                  {call("cancel_slow", "c3")},
                  {call("cancel_slow", "c4", json::object{{"tool_call_id", "c2"}})}};
  auto r = run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05), context_frame(),
                                                      sleep_frame(0.05), context_frame(), sleep_frame(0.1)}}));
  BOOST_CHECK_EQUAL(count<FunctionCallCancelFrame>(r), 1);
  bool refused = false;
  for (auto& f : r.down)
    if (auto* res = frame_cast<FunctionCallResultFrame>(f); res && res->tool_call_id == "c3")
      refused = res->result.as_object().at("cancelled").is_null() && res->result.as_object().contains("running");
  BOOST_CHECK(refused);
  for (auto& f : r.down)
    if (auto* c = frame_cast<FunctionCallCancelFrame>(f)) BOOST_CHECK_EQUAL(c->tool_call_id, "c2");
}

BOOST_AUTO_TEST_CASE(cancel_tool_withdrawn_when_the_tool_is_unregistered) {
  auto llm = std::make_shared<ScriptedLLM>();
  llm->register_function("slow", forever(), false, std::nullopt, true);
  run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  BOOST_CHECK(has_tool(llm->seen.at(0), "cancel_slow"));
  llm->unregister_function("slow");
  run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  BOOST_CHECK(!has_tool(llm->seen.back(), "cancel_slow"));
  BOOST_CHECK(!llm->has_function("cancel_slow"));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(wait_reassurance)

namespace {

std::shared_ptr<ScriptedLLM> reassuring_llm(std::vector<std::string> reply) {
  auto llm = std::make_shared<ScriptedLLM>();
  BOOST_REQUIRE(llm->add_extension(std::make_shared<WaitReassuranceLLMExtension>()));
  llm->reply = std::move(reply);
  return llm;
}

std::string spoken(const RunTestResult& r) {
  std::string out;
  for (auto& f : r.down)
    if (auto* t = frame_cast<LLMTextFrame>(f)) out += t->text;
  return out;
}

}  // namespace

BOOST_AUTO_TEST_CASE(instruction_names_the_mark_and_start_sets_the_interval) {
  auto llm = reassuring_llm({"Still on it."});
  auto r = run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  auto instruction = llm->seen.at(0).system_instruction;
  BOOST_REQUIRE(instruction);
  BOOST_CHECK(instruction->find(WAIT_REASSURANCE_SILENT_MARK) != std::string::npos);
  BOOST_CHECK(instruction->find("{mark}") == std::string::npos);
  bool configured = false;
  for (auto& f : r.up)
    if (auto* u = frame_cast<UserWaitingTimeoutUpdateFrame>(f)) configured = u->timeout == 10.0;
  BOOST_CHECK(configured);
  BOOST_CHECK_EQUAL(spoken(r), "Still on it.");
}

BOOST_AUTO_TEST_CASE(a_reply_opening_with_the_mark_is_dropped_and_reported) {
  auto llm = reassuring_llm({"\xE2\x88", "\x85 ", "nothing to say"});
  auto r = run_sync(run_test(llm, {.frames_to_send = {context_frame(), sleep_frame(0.05)}}));
  BOOST_CHECK_EQUAL(spoken(r), "");
  int silent = 0;
  for (auto& f : r.down)
    if (auto* m = frame_cast<LLMMarkerResponseFrame>(f)) silent += m->kind == "silent";
  BOOST_CHECK_EQUAL(silent, 1);
  int upstream = 0;
  for (auto& f : r.up) upstream += is<LLMMarkerResponseFrame>(f);
  BOOST_CHECK_EQUAL(upstream, 1);
}

BOOST_AUTO_TEST_CASE(a_waiting_user_gets_the_prompt_as_a_developer_message) {
  auto llm = reassuring_llm({"ok"});
  auto waiting = std::make_shared<UserWaitingFrame>();
  waiting->quiet_secs = 9.6;
  auto r = run_sync(run_test(llm, {.frames_to_send = {context_frame(), waiting, sleep_frame(0.05)}}));
  bool asked = false;
  for (auto& f : r.down)
    if (auto* m = frame_cast<LLMMessagesAppendFrame>(f)) {
      auto& message = m->messages.at(0).as_object();
      asked = m->run_llm == true && message.at("role") == "developer" &&
              std::string(message.at("content").as_string()).find("about 10 seconds") != std::string::npos;
    }
  BOOST_CHECK(asked);
}

BOOST_AUTO_TEST_SUITE_END()
