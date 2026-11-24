// String helpers shared by aggregators and services.
#pragma once

#include <optional>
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

std::string trim(std::string_view s);
bool starts_with(std::string_view s, std::string_view prefix);
std::string to_lower(std::string_view s);

/// Base64 encoding/decoding.
std::string base64_encode(std::string_view data);
std::string base64_decode(std::string_view data);

}  // namespace pipecat
