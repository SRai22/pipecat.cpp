#include <boost/test/unit_test.hpp>

#include "pipecat/processors/aggregators/llm_context_summarizer.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/context/llm_context_summarization.hpp"

using namespace pipecat;
using namespace pipecat::context_summarization;
namespace json = boost::json;

namespace {

json::object msg(const char* role, const std::string& content) { return {{"role", role}, {"content", content}}; }

json::array conversation(int turns, bool with_system = true) {
  json::array messages;
  if (with_system) messages.push_back(msg("system", "Be helpful."));
  for (int i = 0; i < turns; ++i) {
    messages.push_back(msg("user", "question " + std::to_string(i)));
    messages.push_back(msg("assistant", "answer " + std::to_string(i)));
  }
  return messages;
}

json::object assistant_call(const char* id) {
  return {{"role", "assistant"},
          {"tool_calls", json::array{json::object{{"id", id}, {"type", "function"},
                                                  {"function", json::object{{"name", "f"}, {"arguments", "{}"}}}}}}};
}

/// Answers inferences with a fixed text and remembers how it was asked.
class SummaryLLM : public LLMService {
 public:
  SummaryLLM() : LLMService(json::object{{"model", "m"}}, {}, std::make_unique<OpenAILLMAdapter>(), "SummaryLLM") {}
  std::optional<std::string> reply = "  The summary.  ";
  InferenceOptions seen;
  std::string seen_prompt;

  Awaitable<std::optional<std::string>> run_inference(const LLMContext& context, InferenceOptions options) override {
    seen = options;
    seen_prompt = std::string(context.messages().at(0).as_object().at("content").as_string());
    co_return reply;
  }

 protected:
  Awaitable<void> process_context(LLMContextPtr) override { co_return; }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(summarization_util)

BOOST_AUTO_TEST_CASE(selects_everything_between_the_system_prompt_and_the_kept_tail) {
  LLMContext ctx(conversation(5));  // system + 10 messages
  auto r = get_messages_to_summarize(ctx, 4);
  BOOST_TEST(r.messages.size() == 6u);  // indexes 1..6
  BOOST_TEST(r.last_summarized_index == 6);
  BOOST_TEST(r.messages[0].as_object().at("content").as_string() == "question 0");
}

BOOST_AUTO_TEST_CASE(nothing_to_summarize_when_the_context_is_short) {
  BOOST_TEST(get_messages_to_summarize(LLMContext(conversation(2)), 4).messages.empty());
  BOOST_TEST(get_messages_to_summarize(LLMContext(conversation(2)), 4).last_summarized_index == -1);
}

BOOST_AUTO_TEST_CASE(stops_before_a_function_call_whose_result_is_not_in_the_range) {
  auto messages = conversation(2);  // system + 4
  messages.push_back(assistant_call("t1"));
  messages.push_back(json::object{{"role", "tool"}, {"tool_call_id", "t1"}, {"content", "IN_PROGRESS"}});
  for (int i = 0; i < 3; ++i) messages.push_back(msg("user", "later " + std::to_string(i)));
  auto r = get_messages_to_summarize(LLMContext(messages), 3);
  // The pending call (index 5) and everything after it stay out of the summary.
  BOOST_TEST(r.last_summarized_index == 4);
}

BOOST_AUTO_TEST_CASE(a_resolved_function_call_is_summarized_with_its_result) {
  auto messages = conversation(1);
  messages.push_back(assistant_call("t1"));
  messages.push_back(json::object{{"role", "tool"}, {"tool_call_id", "t1"}, {"content", "{\"ok\":true}"}});
  for (int i = 0; i < 3; ++i) messages.push_back(msg("user", "later " + std::to_string(i)));
  auto r = get_messages_to_summarize(LLMContext(messages), 3);
  BOOST_TEST(r.last_summarized_index == 4);
}

BOOST_AUTO_TEST_CASE(transcript_labels_roles_tool_calls_and_results) {
  json::array messages{msg("user", "hi"), assistant_call("t1"),
                       json::object{{"role", "tool"}, {"tool_call_id", "t1"}, {"content", "42"}}};
  auto text = format_messages_for_summary(messages);
  BOOST_TEST(text.find("USER: hi") != std::string::npos);
  BOOST_TEST(text.find("TOOL_CALL: f({})") != std::string::npos);
  BOOST_TEST(text.find("TOOL_RESULT[t1]: 42") != std::string::npos);
  // The tool message is written once, not also as a "TOOL: 42" line.
  BOOST_TEST(text.find("TOOL: 42") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(token_estimate_counts_characters_and_overhead) {
  LLMContext ctx(json::array{msg("user", std::string(40, 'x'))});
  BOOST_TEST(estimate_context_tokens(ctx) == 10 + 10);
}

BOOST_AUTO_TEST_CASE(config_validation_and_target_clamping) {
  LLMAutoContextSummarizationConfig bad{.max_context_tokens = std::nullopt, .max_unsummarized_messages = std::nullopt};
  BOOST_CHECK_THROW(bad.normalize(), std::invalid_argument);
  LLMAutoContextSummarizationConfig clamp{.max_context_tokens = 1000};
  clamp.normalize();
  BOOST_TEST(clamp.summary_config.target_context_tokens == 800);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(summarizer)

BOOST_AUTO_TEST_CASE(threshold_requests_a_summary_and_the_result_compresses_the_context) {
  auto context = std::make_shared<LLMContext>(conversation(5));  // system + 10 messages
  LLMAutoContextSummarizationConfig config{.max_context_tokens = std::nullopt, .max_unsummarized_messages = 6};
  config.summary_config.min_messages_after_summary = 2;
  LLMContextSummarizer summarizer(context, config);

  std::shared_ptr<LLMContextSummaryRequestFrame> request;
  std::optional<SummaryAppliedEvent> applied;
  summarizer.add_event_handler("on_request_summarization",
                               [&](std::shared_ptr<LLMContextSummaryRequestFrame> r) { request = std::move(r); });
  summarizer.add_event_handler("on_summary_applied", [&](SummaryAppliedEvent e) { applied = e; });

  run_sync(summarizer.process_frame(std::make_shared<LLMFullResponseStartFrame>()));
  BOOST_REQUIRE(request);
  BOOST_TEST(request->min_messages_to_keep == 2);

  // A second response start doesn't ask again while one is in flight.
  auto first = request;
  request.reset();
  run_sync(summarizer.process_frame(std::make_shared<LLMFullResponseStartFrame>()));
  BOOST_TEST(!request);

  // A result for another request is ignored.
  auto stale = std::make_shared<LLMContextSummaryResultFrame>();
  stale->request_id = "other";
  stale->summary = "x";
  stale->last_summarized_index = 8;
  run_sync(summarizer.process_frame(stale));
  BOOST_TEST(context->messages().size() == 11u);

  auto result = std::make_shared<LLMContextSummaryResultFrame>();
  result->request_id = first->request_id;
  result->summary = "They asked five questions.";
  result->last_summarized_index = 8;
  run_sync(summarizer.process_frame(result));

  // [system] + [summary] + the last 2 messages.
  auto& messages = context->messages();
  BOOST_REQUIRE_EQUAL(messages.size(), 4u);
  BOOST_TEST(messages[0].as_object().at("role").as_string() == "system");
  BOOST_TEST(messages[1].as_object().at("content").as_string() == "Conversation summary: They asked five questions.");
  BOOST_TEST(messages[3].as_object().at("content").as_string() == "answer 4");
  BOOST_REQUIRE(applied);
  BOOST_TEST(applied->original_message_count == 11);
  BOOST_TEST(applied->new_message_count == 4);
  BOOST_TEST(applied->summarized_message_count == 8);
  BOOST_TEST(applied->preserved_message_count == 2);
}

BOOST_AUTO_TEST_CASE(without_auto_trigger_only_the_manual_frame_summarizes) {
  auto context = std::make_shared<LLMContext>(conversation(5));
  LLMAutoContextSummarizationConfig config{.max_context_tokens = std::nullopt, .max_unsummarized_messages = 2};
  LLMContextSummarizer summarizer(context, config, false);
  int requests = 0;
  summarizer.add_event_handler("on_request_summarization",
                               [&](std::shared_ptr<LLMContextSummaryRequestFrame>) { ++requests; });
  run_sync(summarizer.process_frame(std::make_shared<LLMFullResponseStartFrame>()));
  BOOST_TEST(requests == 0);
  run_sync(summarizer.process_frame(std::make_shared<LLMSummarizeContextFrame>()));
  BOOST_TEST(requests == 1);
}

BOOST_AUTO_TEST_CASE(summary_is_skipped_when_the_context_changed_underneath) {
  auto context = std::make_shared<LLMContext>(conversation(5));
  LLMAutoContextSummarizationConfig config{.max_context_tokens = std::nullopt, .max_unsummarized_messages = 6};
  config.summary_config.min_messages_after_summary = 4;
  LLMContextSummarizer summarizer(context, config);
  std::shared_ptr<LLMContextSummaryRequestFrame> request;
  summarizer.add_event_handler("on_request_summarization",
                               [&](std::shared_ptr<LLMContextSummaryRequestFrame> r) { request = std::move(r); });
  run_sync(summarizer.process_frame(std::make_shared<LLMFullResponseStartFrame>()));
  BOOST_REQUIRE(request);
  context->set_messages(conversation(1));  // The conversation was reset meanwhile.
  auto result = std::make_shared<LLMContextSummaryResultFrame>();
  result->request_id = request->request_id;
  result->summary = "x";
  result->last_summarized_index = 6;
  run_sync(summarizer.process_frame(result));
  BOOST_TEST(context->messages().size() == 3u);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(llm_summary)

BOOST_AUTO_TEST_CASE(service_asks_the_llm_with_the_budget_and_prompt) {
  SummaryLLM llm;
  LLMContextSummaryRequestFrame frame;
  frame.context = std::make_shared<LLMContext>(conversation(5));
  frame.min_messages_to_keep = 4;
  frame.target_context_tokens = 123;
  frame.summarization_prompt = "Summarize tersely.";
  auto [summary, index] = run_sync(llm.generate_summary(frame));
  BOOST_TEST(summary == "The summary.");  // Trimmed.
  BOOST_TEST(index == 6);
  BOOST_TEST(llm.seen.max_tokens.value() == 123);
  BOOST_TEST(llm.seen.system_instruction.value() == "Summarize tersely.");
  BOOST_TEST(llm.seen_prompt.starts_with("Conversation history:\nUSER: question 0"));
}

BOOST_AUTO_TEST_CASE(empty_summary_and_empty_selection_are_errors) {
  SummaryLLM llm;
  LLMContextSummaryRequestFrame frame;
  frame.context = std::make_shared<LLMContext>(conversation(5));
  llm.reply = "";
  BOOST_CHECK_THROW(run_sync(llm.generate_summary(frame)), std::runtime_error);
  frame.context = std::make_shared<LLMContext>(conversation(1));
  llm.reply = "x";
  BOOST_CHECK_THROW(run_sync(llm.generate_summary(frame)), std::runtime_error);
}

BOOST_AUTO_TEST_SUITE_END()
