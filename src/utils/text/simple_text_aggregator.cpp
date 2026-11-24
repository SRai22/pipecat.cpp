#include "pipecat/utils/text/simple_text_aggregator.hpp"

#include <cctype>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

bool SimpleTextAggregator::advance_lookahead(std::string_view ch, bool is_punctuation) {
  bool space = ch.size() == 1 && std::isspace(static_cast<unsigned char>(ch[0]));
  // A multi-byte character that does not end sentences is a letter, as in scripts without spaces.
  bool alnum = ch.size() == 1 ? std::isalnum(static_cast<unsigned char>(ch[0])) != 0 : !is_punctuation;
  switch (lookahead_) {
    case Lookahead::Idle:
      return false;
    case Lookahead::AwaitingCharacter:
      if (space || is_punctuation) return false;
      lookahead_ = alnum ? Lookahead::InWord : Lookahead::AwaitingWord;
      return true;
    case Lookahead::AwaitingWord:
      if (alnum) lookahead_ = Lookahead::InWord;
      return false;
    case Lookahead::InWord:
      if (space || is_punctuation) {
        lookahead_ = Lookahead::Idle;
        return true;
      }
      return false;
  }
  return false;
}

std::optional<Aggregation> SimpleTextAggregator::check_sentence_with_lookahead(std::string_view ch, size_t protected_end) {
  bool is_punctuation = is_sentence_ending_punctuation(ch);
  std::optional<Aggregation> result;
  if (advance_lookahead(ch, is_punctuation)) {
    std::string candidate = is_punctuation ? text_.substr(0, text_.size() - ch.size()) : text_;
    if (protected_end) {
      // Sentence ends inside protected text do not count; spaces keep the offsets.
      std::string protected_part;
      for (auto c : utf8_chars(std::string_view(candidate).substr(0, protected_end)))
        protected_part += is_sentence_ending_punctuation(c) ? std::string(c.size(), ' ') : std::string(c);
      candidate = protected_part + candidate.substr(std::min(protected_end, candidate.size()));
    }
    if (size_t eos = match_endofsentence(candidate)) {
      result = Aggregation{strip_spaces(text_.substr(0, eos)), TextType::SENTENCE, std::nullopt};
      text_.erase(0, eos);
      lookahead_ = Lookahead::Idle;
    }
  }
  if (is_punctuation) lookahead_ = Lookahead::AwaitingCharacter;
  return result;
}

Awaitable<std::vector<Aggregation>> SimpleTextAggregator::aggregate(const std::string& text) {
  std::vector<Aggregation> out;
  if (aggregation_type_ == TextType::TOKEN) {
    if (!text.empty()) out.push_back({text, TextType::TOKEN, std::nullopt});
    co_return out;
  }
  for (auto ch : utf8_chars(text)) {
    text_ += ch;
    if (auto result = check_sentence_with_lookahead(ch)) out.push_back(std::move(*result));
  }
  co_return out;
}

Awaitable<std::optional<Aggregation>> SimpleTextAggregator::flush() {
  if (aggregation_type_ == TextType::TOKEN || text_.empty()) co_return std::nullopt;
  auto text = std::move(text_);
  reset_state();
  co_return Aggregation{strip_spaces(text), TextType::SENTENCE, std::nullopt};
}

}  // namespace pipecat
