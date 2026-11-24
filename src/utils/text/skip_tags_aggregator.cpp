#include "pipecat/utils/text/skip_tags_aggregator.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

Awaitable<std::vector<Aggregation>> SkipTagsAggregator::aggregate(const std::string& text) {
  std::vector<Aggregation> out;
  if (aggregation_type_ == TextType::TOKEN) {
    for (auto ch : utf8_chars(text)) {
      text_ += ch;
      auto scan = parse_start_end_tags(text_, tags_, current_tag_, tag_index_);
      current_tag_ = scan.tag;
      tag_index_ = scan.index;
    }
    if (!current_tag_ && !text_.empty()) {
      std::vector<std::string> starts;
      for (auto& tag : tags_) starts.push_back(tag.first);
      size_t held_back = longest_trailing_partial_match(text_, starts);
      size_t yield_length = text_.size() - held_back;
      if (yield_length > 0) {
        auto content = text_.substr(0, yield_length);
        text_.erase(0, yield_length);
        tag_index_ = 0;
        out.push_back({std::move(content), TextType::TOKEN, std::nullopt});
      }
    }
    co_return out;
  }
  for (auto ch : utf8_chars(text)) {
    text_ += ch;
    auto scan = parse_start_end_tags(text_, tags_, current_tag_, tag_index_);
    current_tag_ = scan.tag;
    tag_index_ = scan.index;
    if (current_tag_) continue;
    if (auto result = check_sentence_with_lookahead(ch, closed_tags_offset())) {
      tag_index_ = 0;
      out.push_back(std::move(*result));
    }
  }
  co_return out;
}

size_t SkipTagsAggregator::closed_tags_offset() const {
  size_t offset = 0;
  for (auto& [start, end] : tags_) {
    auto at = text_.rfind(end);
    if (at != std::string::npos) offset = std::max(offset, at + end.size());
  }
  return offset;
}

Awaitable<std::optional<Aggregation>> SkipTagsAggregator::flush() {
  if (aggregation_type_ == TextType::TOKEN) {
    if (text_.empty()) co_return std::nullopt;
    auto text = std::move(text_);
    reset_state();
    co_return Aggregation{std::move(text), TextType::TOKEN, std::nullopt};
  }
  co_return co_await SimpleTextAggregator::flush();
}

}  // namespace pipecat
