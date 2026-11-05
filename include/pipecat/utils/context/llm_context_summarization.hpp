// Context summarization: configuration and the helpers LLM services and aggregators share.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/export.hpp"
#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class LLMContext;
class LLMService;

/// Used when `summarization_timeout` is unset on a request.
inline constexpr double DEFAULT_SUMMARIZATION_TIMEOUT = 120.0;

PIPECAT_API extern const char* const DEFAULT_SUMMARIZATION_PROMPT;

/// How a summary is generated; used by automatic and manual summarization.
struct LLMContextSummaryConfig {
  /// Cap on the generated summary, passed to the LLM as its maximum response length.
  int target_context_tokens = 6000;
  /// Recent messages kept uncompressed after each summarization.
  int min_messages_after_summary = 4;
  /// Instruction for the summarizing LLM; DEFAULT_SUMMARIZATION_PROMPT when unset.
  std::optional<std::string> summarization_prompt;
  /// How the summary is injected into the context; `{summary}` is replaced by its text.
  /// Lets a system prompt tell summaries from live conversation (e.g. XML tags).
  std::string summary_message_template = "Conversation summary: {summary}";
  /// A separate LLM to generate summaries (e.g. a cheaper model); the pipeline's LLM when unset.
  std::shared_ptr<LLMService> llm;
  /// Seconds to wait for the summary before aborting, which unblocks later summarizations.
  double summarization_timeout = DEFAULT_SUMMARIZATION_TIMEOUT;

  std::string summary_prompt() const;
  /// Throws std::invalid_argument on a bad value.
  void validate() const;
};

/// When context is compressed automatically, and how: summarization triggers when
/// either threshold is reached. At least one of them must be set.
struct LLMAutoContextSummarizationConfig {
  /// Context size in tokens (~4 characters each) that triggers summarization. Measures
  /// the context messages only; the service's system instruction is not counted.
  std::optional<int> max_context_tokens = 8000;
  /// New messages since the last summary that trigger summarization.
  std::optional<int> max_unsummarized_messages = 20;
  LLMContextSummaryConfig summary_config;

  /// Throws std::invalid_argument on a bad value; lowers `target_context_tokens` to 80% of
  /// `max_context_tokens` when it exceeds it.
  void normalize();
};

/// The messages a summary covers, and where it ends.
struct LLMMessagesToSummarize {
  boost::json::array messages;
  int last_summarized_index = -1;
};

namespace context_summarization {

/// Estimates tokens as characters / 4.
int estimate_tokens(const std::string& text);
/// Estimates the tokens of all messages: text, images, tool calls and results, and per-message overhead.
int estimate_context_tokens(const LLMContext& context);
/// Selects the messages to summarize: everything but the leading system message, the last
/// `min_messages_to_keep` messages, and function calls still waiting for a result.
LLMMessagesToSummarize get_messages_to_summarize(const LLMContext& context, int min_messages_to_keep);
/// A plain-text transcript of `messages`.
std::string format_messages_for_summary(const boost::json::array& messages);

}  // namespace context_summarization

}  // namespace pipecat
