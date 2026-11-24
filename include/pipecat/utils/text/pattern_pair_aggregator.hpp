// Finds delimited patterns in streamed text and removes, keeps or separates them.
#pragma once

#include <functional>
#include <map>

#include "pipecat/utils/text/simple_text_aggregator.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// What happens to a matched pattern.
enum class MatchAction {
  Remove,     ///< Dropped from the text (the handler still sees it).
  Keep,       ///< Stays in the text, with the sentence it belongs to.
  Aggregate,  ///< Yielded as an aggregation of its own, typed by the pattern.
};

/// Finds `start`...`end` pairs (matched literally, across newlines) of registered types. The aggregations
/// it yields carry `full_match`: the text with its delimiters.
class PatternPairAggregator : public SimpleTextAggregator {
 public:
  using Handler = std::function<Awaitable<void>(const Aggregation&)>;

  using SimpleTextAggregator::SimpleTextAggregator;

  Aggregation text() const override;
  /// Registers a pattern. `type` must not be sentence, word or token. Registering a type again replaces it.
  /// Returns this, for chaining.
  PatternPairAggregator& add_pattern(const std::string& type, std::string start, std::string end,
                                     MatchAction action = MatchAction::Remove);
  /// Called with each match of `type`, once. A handler that throws is logged and does not stop aggregation.
  PatternPairAggregator& on_pattern_match(const std::string& type, Handler handler);

  Awaitable<std::vector<Aggregation>> aggregate(const std::string& text) override;
  Awaitable<std::optional<Aggregation>> flush() override;

 protected:
  void reset_state() override {
    SimpleTextAggregator::reset_state();
    last_processed_position_ = 0;
  }

 private:
  struct Pattern {
    std::string type, start, end;
    MatchAction action;
  };

  Awaitable<std::pair<std::vector<Aggregation>, std::string>> process_complete_patterns(std::string text,
                                                                                         size_t last_processed);
  std::optional<std::pair<size_t, const Pattern*>> match_start_of_pattern(const std::string& text) const;
  static std::optional<size_t> unmatched_start(const std::string& text, const std::string& start, const std::string& end);
  size_t kept_patterns_offset() const;
  std::optional<size_t> earliest_droppable_start(const std::string& text) const;
  std::string trim_trailing_partial_start(std::string text) const;

  std::vector<Pattern> patterns_;
  std::map<std::string, Handler> handlers_;
  size_t last_processed_position_ = 0;
};

}  // namespace pipecat
