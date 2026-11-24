// Turn completion by the LLM: config, the marker-reading extension, the stop strategy, and the whole
// path through the aggregators.
#include <boost/test/unit_test.hpp>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/turns/llm_turn_completion.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

const std::string MARK_COMPLETE = USER_TURN_COMPLETE_MARKER;
const std::string MARK_SHORT = USER_TURN_INCOMPLETE_SHORT_MARKER;
const std::string MARK_LONG = USER_TURN_INCOMPLETE_LONG_MARKER;

/// Streams the next scripted response (a list of text chunks) on each inference; "tool" as a chunk
/// pushes a FunctionCallsStartedFrame instead of text.
class ScriptedLLM : public LLMService {
 public:
  ScriptedLLM() : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "ScriptedLLM") {}
  std::deque<std::vector<std::string>> script;
  int inferences = 0;
  std::vector<std::string> last_roles;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    ++inferences;
    last_roles.clear();
    for (auto& m : context->messages()) last_roles.push_back(std::string(m.as_object().at("role").as_string()));
    std::vector<std::string> chunks = {MARK_COMPLETE, " ok"};
    if (!script.empty()) {
      chunks = std::move(script.front());
      script.pop_front();
    }
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    for (auto& chunk : chunks) {
      if (chunk == "tool")
        co_await push_frame(std::make_shared<FunctionCallsStartedFrame>());
      else
        co_await push_llm_text(chunk);
    }
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }
};

struct ExtensionRun {
  RunTestResult result;
  std::shared_ptr<UserTurnCompletionFrame> report;
  std::vector<std::shared_ptr<LLMMarkerFrame>> markers;
  std::string spoken;
  std::shared_ptr<LLMMarkerResponseFrame> response;
  int inference_completed_down = 0, inference_completed_up = 0;
};

ExtensionRun run_extension(std::vector<std::string> chunks) {
  auto llm = std::make_shared<ScriptedLLM>();
  llm->add_extension(std::make_shared<LLMTurnCompletionExtension>());
  llm->script.push_back(std::move(chunks));
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Hi"}}});
  auto context_frame = std::make_shared<LLMContextFrame>(context);
  ExtensionRun run;
  run.result = run_sync(run_test(llm, {.frames_to_send = {context_frame, std::make_shared<SleepFrame>(0.1)}}));
  for (auto& f : run.result.up) {
    if (auto r = frame_ptr_cast<UserTurnCompletionFrame>(f)) run.report = r;
    if (is<UserTurnInferenceCompletedFrame>(f)) ++run.inference_completed_up;
  }
  for (auto& f : run.result.down) {
    if (auto m = frame_ptr_cast<LLMMarkerFrame>(f)) run.markers.push_back(m);
    if (auto* t = frame_cast<LLMTextFrame>(f)) run.spoken += t->text;
    if (auto r = frame_ptr_cast<LLMMarkerResponseFrame>(f)) run.response = r;
    if (is<UserTurnInferenceCompletedFrame>(f)) ++run.inference_completed_down;
  }
  if (run.report) BOOST_TEST(run.report->context_frame_id.value_or(0) == context_frame->id);
  return run;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(turn_completion_config)

BOOST_AUTO_TEST_CASE(default_texts_carry_the_markers) {
  UserTurnCompletionConfig config;
  auto instructions = config.completion_instructions();
  BOOST_TEST(instructions.find("TURN COMPLETION PROTOCOL") != std::string::npos);
  BOOST_TEST(instructions.find(MARK_COMPLETE) != std::string::npos);
  BOOST_TEST(instructions.find("@C@") == std::string::npos);
  BOOST_TEST(config.short_prompt().find("Generate your " + MARK_COMPLETE + " response now.") != std::string::npos);
  BOOST_TEST(config.long_prompt().find("friendly check-in") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(custom_markers_and_texts_replace_the_defaults) {
  UserTurnCompletionConfig config;
  config.complete_marker = "[Y]";
  config.incomplete_short_marker = "[S]";
  config.incomplete_long_marker = "[L]";
  BOOST_TEST(config.completion_instructions().find("[Y]") != std::string::npos);
  BOOST_TEST(config.completion_instructions().find(MARK_COMPLETE) == std::string::npos);
  config.instructions = "mine";
  config.incomplete_short_prompt = "short";
  BOOST_TEST(config.completion_instructions() == "mine");
  BOOST_TEST(config.short_prompt() == "short");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(turn_completion_extension)

BOOST_AUTO_TEST_CASE(a_complete_marker_is_stripped_and_reported_once) {
  auto run = run_extension({MARK_COMPLETE, " Hello", " there."});
  BOOST_REQUIRE(run.report);
  BOOST_TEST(run.report->kind.value_or("") == "complete");
  BOOST_TEST(run.report->marker.value_or("") == MARK_COMPLETE);
  BOOST_TEST(run.spoken == " Hello there.");  // later chunks flow through as they come
  BOOST_REQUIRE_EQUAL(run.markers.size(), 1u);
  BOOST_TEST(!run.markers[0]->append_to_context_immediately);
  BOOST_TEST(run.inference_completed_up == 1);
  BOOST_TEST(run.inference_completed_down == 1);
  BOOST_REQUIRE(run.response);
  BOOST_TEST(run.response->raw == MARK_COMPLETE + " Hello there.");
  BOOST_TEST(run.response->kind.value_or("") == "complete");
}

BOOST_AUTO_TEST_CASE(a_marker_and_text_in_one_chunk_are_split) {
  auto run = run_extension({MARK_COMPLETE + " Hi!"});
  BOOST_TEST(run.spoken == "Hi!");
  BOOST_TEST(run.report->kind.value_or("") == "complete");
}

BOOST_AUTO_TEST_CASE(an_incomplete_marker_is_the_whole_response) {
  auto run = run_extension({MARK_SHORT, " Please", " continue"});
  BOOST_TEST(run.report->kind.value_or("") == "short");
  BOOST_TEST(run.spoken.empty());
  BOOST_REQUIRE_EQUAL(run.markers.size(), 1u);
  BOOST_TEST(run.markers[0]->append_to_context_immediately);
  BOOST_TEST(run.inference_completed_up == 0);
  auto long_run = run_extension({MARK_LONG});
  BOOST_TEST(long_run.report->kind.value_or("") == "long");
}

BOOST_AUTO_TEST_CASE(a_response_without_a_marker_is_spoken_and_reports_no_kind) {
  auto run = run_extension({"No", " marker."});
  BOOST_REQUIRE(run.report);
  BOOST_TEST(!run.report->kind.has_value());
  BOOST_TEST(run.spoken == "No marker.");
}

BOOST_AUTO_TEST_CASE(a_tool_call_before_any_marker_reports_a_complete_turn) {
  auto run = run_extension({"tool"});
  BOOST_REQUIRE(run.report);
  BOOST_TEST(run.report->kind.value_or("") == "complete");
  BOOST_TEST(!run.report->marker.has_value());
}

BOOST_AUTO_TEST_CASE(the_extension_contributes_the_instructions) {
  auto llm = std::make_shared<ScriptedLLM>();
  llm->add_extension(std::make_shared<LLMTurnCompletionExtension>());
  BOOST_TEST(llm->get_extension<LLMTurnCompletionExtension>() != nullptr);
}

BOOST_AUTO_TEST_SUITE_END()

//
// Through the aggregators
//

namespace {

struct Conversation {
  std::shared_ptr<ScriptedLLM> llm = std::make_shared<ScriptedLLM>();
  LLMContextPtr context = std::make_shared<LLMContext>();
  std::vector<std::string> transcripts;  // assistant turns as the application sees them
  RunTestResult result;
};

/// The user says something, then `after` runs (more frames); the LLM answers with the scripted responses.
Conversation converse(std::vector<std::vector<std::string>> responses, std::vector<FramePtr> after,
                      UserTurnCompletionConfig config = {}) {
  Conversation c;
  for (auto& r : responses) c.llm->script.push_back(std::move(r));
  UserTurnStrategies strategies;
  strategies.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(0.1, false)};
  LLMUserAggregatorParams params;
  params.user_turn_strategies = filter_incomplete_user_turn_strategies(std::move(config), std::move(strategies));
  LLMContextAggregatorPair pair(c.context, params);
  pair.assistant()->add_event_handler("on_assistant_turn_stopped",
                                      [&c](AssistantTurnStoppedMessage m) { c.transcripts.push_back(m.content); });
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.user(), c.llm, pair.assistant()});
  std::vector<FramePtr> frames{std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                               std::make_shared<TranscriptionFrame>("hello", "user", time_now_iso8601()),
                               std::make_shared<VADUserStoppedSpeakingFrame>(0.2)};
  for (auto& f : after) frames.push_back(f);
  c.result = run_sync(run_test(pipeline, {.frames_to_send = std::move(frames)}));
  return c;
}

std::vector<std::string> assistant_messages(const LLMContext& context) {
  std::vector<std::string> out;
  for (auto& m : context.messages()) {
    auto& o = m.as_object();
    if (o.at("role").as_string() == "assistant" && o.contains("content")) out.push_back(std::string(o.at("content").as_string()));
  }
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(turn_completion_flow)

BOOST_AUTO_TEST_CASE(a_complete_turn_ends_the_user_turn_and_the_context_keeps_the_marker) {
  auto c = converse({{MARK_COMPLETE, " Hello", " there."}}, {std::make_shared<SleepFrame>(0.8)});
  BOOST_TEST(c.llm->inferences == 1);
  auto messages = assistant_messages(*c.context);
  BOOST_REQUIRE_EQUAL(messages.size(), 1u);
  BOOST_TEST(messages[0] == MARK_COMPLETE + " Hello there.");
  BOOST_REQUIRE_EQUAL(c.transcripts.size(), 1u);
  BOOST_TEST(c.transcripts[0] == "Hello there.");  // the application sees the words
  bool stopped = false;
  for (auto& f : c.result.down) stopped |= is<UserStoppedSpeakingFrame>(f);
  BOOST_TEST(stopped);
}

BOOST_AUTO_TEST_CASE(an_incomplete_turn_is_reprompted_after_the_timeout) {
  UserTurnCompletionConfig config;
  config.incomplete_short_timeout = 0.2;
  auto c = converse({{MARK_SHORT}, {MARK_COMPLETE, " Go", " ahead."}}, {std::make_shared<SleepFrame>(1.2)}, config);
  BOOST_TEST(c.llm->inferences == 2);
  // The marker is its own context entry; the re-prompt is a developer message that follows it.
  auto& roles = c.llm->last_roles;
  BOOST_TEST(std::ranges::count(roles, "developer") == 1);
  auto messages = assistant_messages(*c.context);
  BOOST_REQUIRE_EQUAL(messages.size(), 2u);
  BOOST_TEST(messages[0] == MARK_SHORT);
  BOOST_TEST(messages[1] == MARK_COMPLETE + " Go ahead.");
}

BOOST_AUTO_TEST_CASE(the_user_speaking_again_cancels_the_reprompt) {
  UserTurnCompletionConfig config;
  config.incomplete_long_timeout = 0.4;
  auto c = converse({{MARK_LONG}, {MARK_COMPLETE, " Yes."}},
                    {std::make_shared<SleepFrame>(0.3), std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                     std::make_shared<TranscriptionFrame>("more", "user", time_now_iso8601()),
                     std::make_shared<VADUserStoppedSpeakingFrame>(0.2), std::make_shared<SleepFrame>(1.0)},
                    config);
  // No re-prompt ran: the second inference answered the user's next words.
  BOOST_TEST(c.llm->inferences == 2);
  BOOST_TEST(std::ranges::count(c.llm->last_roles, "developer") == 0);
}

BOOST_AUTO_TEST_SUITE_END()
