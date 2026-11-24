#include "pipecat/utils/text/pattern_pair_aggregator.hpp"

#include <algorithm>
#include <stdexcept>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

struct Span {
  size_t begin, end;  ///< The whole match, delimiters included.
  size_t content_begin, content_end;
};

/// The non-overlapping `start`...`end` spans of `text`, left to right (the end is the first one after the start).
std::vector<Span> find_spans(const std::string& text, const std::string& start, const std::string& end) {
  std::vector<Span> spans;
  if (start.empty() || end.empty()) return spans;
  for (size_t from = 0;;) {
    auto s = text.find(start, from);
    if (s == std::string::npos) break;
    auto e = text.find(end, s + start.size());
    if (e == std::string::npos) break;
    spans.push_back({s, e + end.size(), s + start.size(), e});
    from = e + end.size();
  }
  return spans;
}

}  // namespace

Aggregation PatternPairAggregator::text() const {
  auto pattern = match_start_of_pattern(text_);
  return {trim(text_), pattern ? pattern->second->type : std::string(TextType::SENTENCE), std::nullopt};
}

PatternPairAggregator& PatternPairAggregator::add_pattern(const std::string& type, std::string start, std::string end,
                                                          MatchAction action) {
  if (type == TextType::SENTENCE || type == TextType::WORD || type == TextType::TOKEN)
    throw std::invalid_argument("The text type '" + type +
                                "' is reserved for default behavior and can not be used for custom patterns.");
  Pattern pattern{type, std::move(start), std::move(end), action};
  for (auto& existing : patterns_) {
    if (existing.type == type) {
      existing = std::move(pattern);
      return *this;
    }
  }
  patterns_.push_back(std::move(pattern));
  return *this;
}

PatternPairAggregator& PatternPairAggregator::on_pattern_match(const std::string& type, Handler handler) {
  handlers_[type] = std::move(handler);
  return *this;
}

Awaitable<std::pair<std::vector<Aggregation>, std::string>> PatternPairAggregator::process_complete_patterns(
    std::string text, size_t last_processed) {
  std::vector<Aggregation> all_matches;
  std::string processed = std::move(text);
  for (auto& pattern : patterns_) {
    // The spans are those of the text as it stood when this pattern's turn came.
    for (auto& span : find_spans(processed, pattern.start, pattern.end)) {
      Aggregation match{trim(processed.substr(span.content_begin, span.content_end - span.content_begin)), pattern.type,
                        processed.substr(span.begin, span.end - span.begin)};
      bool already_processed = span.end <= last_processed;
      if (!already_processed) {
        if (auto handler = handlers_.find(pattern.type); handler != handlers_.end()) {
          std::exception_ptr error;
          try {
            co_await handler->second(match);
          } catch (...) {
            error = std::current_exception();
          }
          if (error && is_cancellation(error)) std::rethrow_exception(error);
          if (error) logger::error("Error in pattern handler for {}: {}", pattern.type, exception_message(error));
        }
      }
      if (pattern.action == MatchAction::Remove) {
        // Removes the first occurrence of the matched text, as the spans' offsets move with each removal.
        if (!already_processed) {
          if (auto at = processed.find(*match.full_match); at != std::string::npos)
            processed.erase(at, match.full_match->size());
        }
      } else {
        all_matches.push_back(std::move(match));
      }
    }
  }
  co_return std::pair{std::move(all_matches), std::move(processed)};
}

std::optional<size_t> PatternPairAggregator::unmatched_start(const std::string& text, const std::string& start,
                                                              const std::string& end) {
  if (start.empty()) return std::nullopt;
  auto spans = find_spans(text, start, end);
  size_t from = 0;
  while (true) {
    auto index = text.find(start, from);
    if (index == std::string::npos) return std::nullopt;
    auto inside = std::ranges::find_if(spans, [&](auto& s) { return s.begin <= index && index < s.end; });
    if (inside == spans.end()) return index;
    from = inside->end;
  }
}

std::optional<std::pair<size_t, const PatternPairAggregator::Pattern*>> PatternPairAggregator::match_start_of_pattern(
    const std::string& text) const {
  for (auto& pattern : patterns_)
    if (auto index = unmatched_start(text, pattern.start, pattern.end)) return std::pair{*index, &pattern};
  return std::nullopt;
}

Awaitable<std::vector<Aggregation>> PatternPairAggregator::aggregate(const std::string& text) {
  std::vector<Aggregation> out;
  for (auto ch : utf8_chars(text)) {
    text_ += ch;
    auto [patterns, processed] = co_await process_complete_patterns(text_, last_processed_position_);
    last_processed_position_ = text_.size();
    text_ = std::move(processed);

    if (!patterns.empty()) {
      if (patterns.size() > 1)
        logger::warning("Multiple patterns matched; only the first ({}) is returned.", patterns[0].type);
      auto it = std::ranges::find_if(patterns_, [&](auto& p) { return p.type == patterns[0].type; });
      if (it->action == MatchAction::Aggregate) {
        text_.clear();
        out.push_back(std::move(patterns[0]));
        continue;
      }
    }
    if (auto start = match_start_of_pattern(text_)) {
      // Inside an open pattern: wait for its end, unless sentence text came before an aggregated pattern.
      if (start->first == 0 || start->second->action != MatchAction::Aggregate) continue;
      auto before = text_.substr(0, start->first);
      text_.erase(0, start->first);
      out.push_back({trim(before), aggregation_type_ == TextType::TOKEN ? TextType::TOKEN : TextType::SENTENCE, before});
      continue;
    }
    if (aggregation_type_ != TextType::TOKEN) {
      if (auto sentence = check_sentence_with_lookahead(ch, kept_patterns_offset())) {
        sentence->full_match = sentence->text;
        out.push_back(std::move(*sentence));
      }
    }
  }
  if (aggregation_type_ == TextType::TOKEN && !text_.empty() && !match_start_of_pattern(text_)) {
    // Text that may be the start of a delimiter split across chunks is held back.
    std::vector<std::string> starts;
    for (auto& p : patterns_) starts.push_back(p.start);
    size_t yield_length = text_.size() - longest_trailing_partial_match(text_, starts);
    if (yield_length > 0) {
      auto content = text_.substr(0, yield_length);
      text_.erase(0, yield_length);
      last_processed_position_ = text_.size();
      out.push_back({content, TextType::TOKEN, content});
    }
  }
  co_return out;
}

size_t PatternPairAggregator::kept_patterns_offset() const {
  size_t offset = 0;
  for (auto& p : patterns_) {
    if (p.action != MatchAction::Keep) continue;
    if (auto at = text_.rfind(p.end); at != std::string::npos) offset = std::max(offset, at + p.end.size());
  }
  return offset;
}

std::optional<size_t> PatternPairAggregator::earliest_droppable_start(const std::string& text) const {
  std::optional<size_t> earliest;
  for (auto& p : patterns_) {
    if (p.action == MatchAction::Keep) continue;
    if (auto index = unmatched_start(text, p.start, p.end); index && (!earliest || *index < *earliest)) earliest = index;
  }
  return earliest;
}

std::string PatternPairAggregator::trim_trailing_partial_start(std::string text) const {
  size_t max_trim = 0;
  for (auto& p : patterns_) {
    if (p.action == MatchAction::Keep || p.start.empty()) continue;
    for (size_t length = std::min(p.start.size() - 1, text.size()); length > 0; --length) {
      if (text.ends_with(std::string_view(p.start).substr(0, length))) {
        max_trim = std::max(max_trim, length);
        break;
      }
    }
  }
  text.resize(text.size() - max_trim);
  return text;
}

Awaitable<std::optional<Aggregation>> PatternPairAggregator::flush() {
  // An unclosed pattern that would have been dropped is dropped now, and a dangling piece of its start with it.
  auto cut = earliest_droppable_start(text_);
  auto result = cut ? text_.substr(0, *cut) : text_;
  result = trim_trailing_partial_start(std::move(result));
  reset_state();
  auto stripped = trim(result);
  if (stripped.empty()) co_return std::nullopt;
  co_return Aggregation{std::move(stripped), aggregation_type_ == TextType::TOKEN ? TextType::TOKEN : TextType::SENTENCE,
                        std::move(result)};
}

}  // namespace pipecat
