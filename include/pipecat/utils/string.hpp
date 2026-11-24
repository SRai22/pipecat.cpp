// String helpers shared by aggregators and services.
#pragma once

#include <optional>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A piece of text to join, and whether it already carries its own spacing
/// (LLM tokens do; STT transcripts usually don't).
struct TextPartForConcatenation {
  std::string text;
  bool includes_inter_part_spaces = false;
};

/// Joins text parts, adding spaces only where the parts don't carry them.
std::string concatenate_aggregated_text(const std::vector<TextPartForConcatenation>& parts);

/// Counts spoken words: whitespace-separated tokens, except that each Chinese or Japanese letter
/// (ideograph, hiragana, katakana) counts as a word of its own, as those scripts have no spaces. Punctuation
/// does not count, and a run of other characters in the same token (a Latin word, a number) is one word.
int count_spoken_words(const std::string& text);

/// Current UTC time as ISO 8601 with milliseconds, e.g. "2026-10-31T12:00:00.000Z".
std::string time_now_iso8601();

/// Position just past the first sentence end in `text`, or 0 if no sentence ends.
size_t match_endofsentence(std::string_view text);

/// A pair of tags that wrap text to be handled as a unit, e.g. `{"<spell>", "</spell>"}`.
using StartEndTags = std::pair<std::string, std::string>;

/// Where `parse_start_end_tags` stopped: the tag (an index into `tags`) the text ends inside, if any, and
/// where to resume scanning.
struct TagScan {
  std::optional<size_t> tag;
  size_t index = 0;
};

/// Scans `text` from `index`: inside a tag, for its end tag; outside one, for the earliest start tag of any
/// pair, and then for that pair's end tag after it. A pair whose start and end are the same (`^^`) is
/// found the same way.
TagScan parse_start_end_tags(std::string_view text, const std::vector<StartEndTags>& tags, std::optional<size_t> current,
                             size_t index);

/// Length of the longest suffix of `text` that is a proper prefix of one of `candidates`: a delimiter
/// split across two chunks, to be held back until the next one completes it.
size_t longest_trailing_partial_match(std::string_view text, const std::vector<std::string>& candidates);

/// Whether the UTF-8 character `ch` can end a sentence (Latin, CJK, Devanagari, Arabic, Ethiopic, ...).
bool is_sentence_ending_punctuation(std::string_view ch);

/// Splits UTF-8 text into its characters.
std::vector<std::string_view> utf8_chars(std::string_view text);

/// Removes leading and trailing spaces (only ' ', as Python's `strip(" ")`).
std::string strip_spaces(std::string_view s);

std::string trim(std::string_view s);
bool starts_with(std::string_view s, std::string_view prefix);
std::string to_lower(std::string_view s);

/// Base64 encoding/decoding.
std::string base64_encode(std::string_view data);
std::string base64_decode(std::string_view data);

}  // namespace pipecat
