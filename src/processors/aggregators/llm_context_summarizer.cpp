#include "pipecat/processors/aggregators/llm_context_summarizer.hpp"

#include <format>

#include "pipecat/services/llm_service.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

LLMContextSummarizer::LLMContextSummarizer(LLMContextPtr context, LLMAutoContextSummarizationConfig config,
                                           bool auto_trigger)
    : BaseObject(default_object_name("LLMContextSummarizer")),
      context_(std::move(context)),
      config_(std::move(config)),
      auto_trigger_(auto_trigger) {
  config_.normalize();
  register_event_handler("on_request_summarization", true);
  register_event_handler("on_summary_applied");
}

Awaitable<void> LLMContextSummarizer::setup(const FrameProcessorSetup& setup) {
  co_await BaseObject::setup(*setup.task_manager);
}

Awaitable<void> LLMContextSummarizer::cleanup() {
  co_await BaseObject::cleanup();
  if (dedicated_task_) co_await cancel_task(std::exchange(dedicated_task_, nullptr));
  clear_summarization_state();
}

void LLMContextSummarizer::clear_summarization_state() {
  if (in_progress_) logger::debug("{}: Clearing pending summarization", name());
  in_progress_ = false;
  pending_request_id_.clear();
}

Awaitable<void> LLMContextSummarizer::process_frame(FramePtr frame) {
  if (is<LLMFullResponseStartFrame>(frame)) {
    if (should_summarize()) co_await request_summarization();
  } else if (auto* manual = frame_cast<LLMSummarizeContextFrame>(frame)) {
    if (in_progress_) {
      logger::debug("{}: Summarization already in progress, ignoring manual request", name());
    } else {
      co_await request_summarization(manual->config);
    }
  } else if (auto result = frame_ptr_cast<LLMContextSummaryResultFrame>(frame)) {
    co_await handle_summary_result(result);
  } else if (is<InterruptionFrame>(frame)) {
    in_progress_ = false;
  }
}

int LLMContextSummarizer::leading_system_message_count() const {
  auto& messages = context_->messages();
  if (messages.empty() || !messages[0].is_object() || is_llm_specific_message(messages[0].as_object())) return 0;
  auto* role = messages[0].as_object().if_contains("role");
  return role && role->is_string() && role->as_string() == "system" ? 1 : 0;
}

/// Messages added since the last summary: not counting the system message nor the summary message
/// itself, both worked out from the current context so replacing the messages resets the count.
int LLMContextSummarizer::messages_since_summary() const {
  auto& messages = context_->messages();
  int excluded = leading_system_message_count();
  if (summary_message_ && static_cast<int>(messages.size()) > excluded && messages[excluded] == *summary_message_)
    ++excluded;
  return static_cast<int>(messages.size()) - excluded;
}

bool LLMContextSummarizer::should_summarize() const {
  if (!auto_trigger_ || in_progress_) return false;
  int tokens = context_summarization::estimate_context_tokens(*context_);
  int since = messages_since_summary();
  bool token_limit = config_.max_context_tokens && tokens >= *config_.max_context_tokens;
  bool message_limit = config_.max_unsummarized_messages && since >= *config_.max_unsummarized_messages;
  if (!token_limit && !message_limit) return false;
  logger::debug("{}: Summarization needed: ~{} tokens, {} messages since the last summary", name(), tokens, since);
  return true;
}

Awaitable<void> LLMContextSummarizer::request_summarization(std::optional<LLMContextSummaryConfig> config_override) {
  auto summary_config = config_override.value_or(config_.summary_config);
  auto request = std::make_shared<LLMContextSummaryRequestFrame>();
  request->request_id = std::format("{}-{}", name(), ++next_request_);
  request->context = context_;
  request->min_messages_to_keep = summary_config.min_messages_after_summary;
  request->target_context_tokens = summary_config.target_context_tokens;
  request->summarization_prompt = summary_config.summary_prompt();
  request->summarization_timeout = summary_config.summarization_timeout;
  in_progress_ = true;
  pending_request_id_ = request->request_id;
  logger::debug("{}: Sending summarization request (request_id={})", name(), request->request_id);
  if (summary_config.llm) {
    if (dedicated_task_) co_await cancel_task(std::exchange(dedicated_task_, nullptr));
    dedicated_task_ = create_task(generate_with_dedicated_llm(summary_config.llm, request), "dedicated_llm_summary");
  } else {
    co_await call_event_handler("on_request_summarization", request);
  }
}

Awaitable<void> LLMContextSummarizer::generate_with_dedicated_llm(std::shared_ptr<LLMService> llm,
                                                                  std::shared_ptr<LLMContextSummaryRequestFrame> frame) {
  // The dedicated LLM isn't in the pipeline, so its summary is fed back here directly.
  auto result = std::make_shared<LLMContextSummaryResultFrame>();
  result->request_id = frame->request_id;
  double timeout = frame->summarization_timeout.value_or(DEFAULT_SUMMARIZATION_TIMEOUT);
  std::exception_ptr failure;
  try {
    std::tie(result->summary, result->last_summarized_index) =
        co_await wait_for(llm->generate_summary(*frame), Seconds(timeout));
  } catch (const TimeoutError&) {
    result->error = std::format("Context summarization timed out after {}s", timeout);
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure) {
    if (is_cancellation(failure)) std::rethrow_exception(failure);
    result->error = "Error generating context summary: " + exception_message(failure);
  }
  if (result->error) logger::error("{}: {}", name(), *result->error);
  dedicated_task_ = nullptr;
  co_await handle_summary_result(result);
}

Awaitable<void> LLMContextSummarizer::handle_summary_result(std::shared_ptr<LLMContextSummaryResultFrame> frame) {
  if (frame->request_id != pending_request_id_) {
    logger::debug("{}: Ignoring stale summary result (request_id={})", name(), frame->request_id);
    co_return;
  }
  clear_summarization_state();
  if (frame->error) {
    logger::error("{}: Context summarization failed: {}", name(), *frame->error);
    co_return;
  }
  if (!validate_summary_context(frame->last_summarized_index)) {
    logger::warning("{}: Context state changed, skipping summary application", name());
    co_return;
  }
  co_await apply_summary(frame->summary, frame->last_summarized_index);
}

bool LLMContextSummarizer::validate_summary_context(int last_summarized_index) const {
  int count = static_cast<int>(context_->messages().size());
  if (last_summarized_index < 0 || last_summarized_index >= count) return false;
  return count - 1 - last_summarized_index >= config_.summary_config.min_messages_after_summary;
}

Awaitable<void> LLMContextSummarizer::apply_summary(const std::string& summary, int last_summarized_index) {
  auto& config = config_.summary_config;
  auto& messages = context_->messages();
  int system_preserved = leading_system_message_count();

  json::array rebuilt;
  if (system_preserved) rebuilt.push_back(messages[0]);
  auto content = config.summary_message_template;
  if (auto pos = content.find("{summary}"); pos != std::string::npos) content.replace(pos, 9, summary);
  json::value summary_message = json::object{{"role", "user"}, {"content", content}};
  rebuilt.push_back(summary_message);
  for (size_t i = static_cast<size_t>(last_summarized_index) + 1; i < messages.size(); ++i) rebuilt.push_back(messages[i]);

  SummaryAppliedEvent event;
  event.original_message_count = static_cast<int>(messages.size());
  event.new_message_count = static_cast<int>(rebuilt.size());
  event.summarized_message_count = last_summarized_index + 1 - system_preserved;
  event.preserved_message_count = static_cast<int>(messages.size()) - 1 - last_summarized_index;
  context_->set_messages(std::move(rebuilt));
  summary_message_ = std::move(summary_message);
  logger::info("{}: Applied context summary, compressed {} messages into a summary. Context now has {} messages (was {})",
               name(), event.summarized_message_count, event.new_message_count, event.original_message_count);
  co_await call_event_handler("on_summary_applied", event);
}

}  // namespace pipecat
