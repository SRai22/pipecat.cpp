// Sentence aggregation that never ends a sentence inside a pair of tags.
#pragma once

#include "pipecat/utils/string.hpp"
#include "pipecat/utils/text/simple_text_aggregator.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Keeps text between start and end tags (e.g. `<spell>` `</spell>`) together, however long. In TOKEN mode,
/// text inside an open tag is held until it closes, and a start tag split across chunks is held back.
class SkipTagsAggregator : public SimpleTextAggregator {
 public:
  explicit SkipTagsAggregator(std::vector<StartEndTags> tags, std::string aggregation_type = TextType::SENTENCE)
      : SimpleTextAggregator(std::move(aggregation_type)), tags_(std::move(tags)) {}

  const std::vector<StartEndTags>& tags() const { return tags_; }
  Awaitable<std::vector<Aggregation>> aggregate(const std::string& text) override;
  Awaitable<std::optional<Aggregation>> flush() override;

 protected:
  void reset_state() override {
    SimpleTextAggregator::reset_state();
    current_tag_.reset();
    tag_index_ = 0;
  }

 private:
  size_t closed_tags_offset() const;

  std::vector<StartEndTags> tags_;
  std::optional<size_t> current_tag_;
  size_t tag_index_ = 0;
};

}  // namespace pipecat
