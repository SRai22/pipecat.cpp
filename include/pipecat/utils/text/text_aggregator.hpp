// Text aggregators: decide when streamed LLM text is ready to be spoken.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "pipecat/frames/frames.hpp"
#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/logger.hpp"
#include "pipecat/utils/string.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Aggregated text and what it represents: a `TextType` such as a sentence, or a custom type such as "code".
struct Aggregation {
  std::string text;
  std::string type = TextType::SENTENCE;
  /// For a pattern match: the text with its delimiters. Unset otherwise.
  std::optional<std::string> full_match;
};

/// Accumulates LLM text and yields it in units to speak. Aggregators may also rewrite text as they go (for
/// example, drop reasoning blocks).
class TextAggregator {
 public:
  /// `aggregation_type`: TextType::SENTENCE buffers to sentence ends, TextType::TOKEN passes text through.
  explicit TextAggregator(std::string aggregation_type = TextType::SENTENCE)
      : aggregation_type_(std::move(aggregation_type)) {}
  virtual ~TextAggregator() = default;

  const std::string& aggregation_type() const { return aggregation_type_; }
  /// The text accumulated so far.
  virtual Aggregation text() const = 0;
  /// Adds text; returns the aggregations it completes.
  virtual Awaitable<std::vector<Aggregation>> aggregate(const std::string& text) = 0;
  /// Returns what is pending at the end of a response, if anything.
  virtual Awaitable<std::optional<Aggregation>> flush() = 0;
  /// Drops what an interruption makes stale.
  virtual Awaitable<void> handle_interruption() = 0;
  /// Back to the initial state.
  virtual Awaitable<void> reset() = 0;

 protected:
  std::string aggregation_type_;
};

}  // namespace pipecat
