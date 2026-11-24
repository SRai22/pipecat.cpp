// Aggregates text into sentences.
#pragma once

#include "pipecat/utils/text/text_aggregator.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Yields a sentence once the first character of the next word shows it has ended (so "3." + "50" and
/// "Dr." + " Smith" are not split). In TOKEN mode text passes straight through.
class SimpleTextAggregator : public TextAggregator {
 public:
  using TextAggregator::TextAggregator;

  Aggregation text() const override { return {strip_spaces(text_), TextType::SENTENCE, std::nullopt}; }
  Awaitable<std::vector<Aggregation>> aggregate(const std::string& text) override;
  Awaitable<std::optional<Aggregation>> flush() override;
  Awaitable<void> handle_interruption() override { reset_state(); co_return; }
  Awaitable<void> reset() override { reset_state(); co_return; }

 protected:
  /// Checks whether the sentence ended with `ch`, which was just appended to the text. Sentence ends inside
  /// the first `protected_end` bytes are ignored.
  std::optional<Aggregation> check_sentence_with_lookahead(std::string_view ch, size_t protected_end = 0);
  virtual void reset_state() { text_.clear(); lookahead_ = Lookahead::Idle; }

  enum class Lookahead { Idle, AwaitingCharacter, AwaitingWord, InWord };
  bool advance_lookahead(std::string_view ch, bool is_punctuation);

  std::string text_;
  Lookahead lookahead_ = Lookahead::Idle;
};

}  // namespace pipecat
