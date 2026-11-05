// Compresses a conversation's older messages into a summary.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/frames/frames.hpp"
#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/base_object.hpp"
#include "pipecat/utils/context/llm_context_summarization.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Sent with `on_summary_applied`.
struct SummaryAppliedEvent {
  int original_message_count = 0;
  int new_message_count = 0;
  /// Messages compressed into the summary.
  int summarized_message_count = 0;
  /// Recent messages kept uncompressed.
  int preserved_message_count = 0;
};

/// Manages context summarization, either automatically when the token or message
/// thresholds are reached or on demand when an LLMSummarizeContextFrame arrives.
///
/// Fed every frame the assistant aggregator sees: an LLMFullResponseStartFrame checks the
/// thresholds, and an LLMContextSummaryResultFrame applies the summary, rebuilding the
/// context as [first system message] + [summary message] + [recent messages]. With
/// `auto_trigger` false only LLMSummarizeContextFrame triggers it; both can coexist.
/// A request goes to the pipeline's LLM through `on_request_summarization`, or to
/// `summary_config.llm` directly when one is set. An interruption forgets a request in
/// flight, so a stale result is ignored.
///
/// Events: on_request_summarization(std::shared_ptr<LLMContextSummaryRequestFrame>),
/// on_summary_applied(SummaryAppliedEvent)
class LLMContextSummarizer : public BaseObject {
 public:
  LLMContextSummarizer(LLMContextPtr context, LLMAutoContextSummarizationConfig config = {}, bool auto_trigger = true);

  using BaseObject::setup;
  Awaitable<void> setup(const FrameProcessorSetup& setup);
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame);

 private:
  int leading_system_message_count() const;
  int messages_since_summary() const;
  bool should_summarize() const;
  Awaitable<void> request_summarization(std::optional<LLMContextSummaryConfig> config_override = std::nullopt);
  Awaitable<void> generate_with_dedicated_llm(std::shared_ptr<LLMService> llm,
                                              std::shared_ptr<LLMContextSummaryRequestFrame> frame);
  Awaitable<void> handle_summary_result(std::shared_ptr<LLMContextSummaryResultFrame> frame);
  bool validate_summary_context(int last_summarized_index) const;
  Awaitable<void> apply_summary(const std::string& summary, int last_summarized_index);
  void clear_summarization_state();

  LLMContextPtr context_;
  LLMAutoContextSummarizationConfig config_;
  bool auto_trigger_;
  bool in_progress_ = false;
  std::string pending_request_id_;
  /// The summary message the last summary injected, while it still sits after the system message.
  std::optional<boost::json::value> summary_message_;
  Task dedicated_task_;
  uint64_t next_request_ = 0;
};

}  // namespace pipecat
