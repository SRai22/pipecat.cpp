#include "pipecat/utils/string.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <format>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

std::string trim(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

bool starts_with(std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; }

std::string to_lower(std::string_view s) {
  std::string out(s);
  for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string concatenate_aggregated_text(const std::vector<TextPartForConcatenation>& parts) {
  std::string result;
  bool last_spaces = false;
  for (const auto& part : parts) {
    if (part.text.empty()) continue;
    if (result.empty()) {
      result += part.text;
    } else if (part.includes_inter_part_spaces && last_spaces) {
      result += part.text;
    } else if (!part.includes_inter_part_spaces && !last_spaces) {
      result += " ";
      result += part.text;
    } else {
      // A transition between a run with spacing and one without.
      if (!std::isspace(static_cast<unsigned char>(result.back())) &&
          !std::isspace(static_cast<unsigned char>(part.text.front())))
        result += " ";
      result += part.text;
    }
    last_spaces = part.includes_inter_part_spaces;
  }
  return trim(result);
}

namespace {

// Multi-byte sentence enders that never need disambiguation (CJK, Devanagari, ...).
constexpr std::array<std::string_view, 8> UNAMBIGUOUS_ENDERS = {"。", "！", "？", "；", "।", "؟", "۔", "።"};

constexpr std::array<std::string_view, 24> ABBREVIATIONS = {
    "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc", "e.g", "i.e",
    "inc", "ltd", "co", "corp", "mt", "no", "fig", "approx", "dept", "est", "gen", "gov"};

bool is_latin_ender(char c) { return c == '.' || c == '!' || c == '?' || c == ';'; }

bool is_closing(char c) { return c == '"' || c == '\'' || c == ')' || c == ']'; }

/// Whether the '.' at `pos` ends a numbered-list marker ("1. ") at the start of a line, which stays with its item.
bool is_list_marker_period(std::string_view text, size_t pos) {
  auto blank = [](char c) { return c == ' ' || c == '\t'; };
  if (pos + 1 >= text.size() || !blank(text[pos + 1])) return false;
  size_t digits = pos;
  while (digits > 0 && std::isdigit(static_cast<unsigned char>(text[digits - 1]))) --digits;
  if (digits == pos) return false;
  while (digits > 0 && blank(text[digits - 1])) --digits;
  return digits == 0 || text[digits - 1] == '\n';
}

/// Whether the '.' at `pos` ends a sentence rather than an abbreviation or number.
bool period_ends_sentence(std::string_view text, size_t pos) {
  if (is_list_marker_period(text, pos)) return false;
  // Decimal number: digit '.' digit.
  if (pos > 0 && pos + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[pos - 1])) &&
      std::isdigit(static_cast<unsigned char>(text[pos + 1])))
    return false;
  // The word before the period.
  size_t start = pos;
  while (start > 0 && !std::isspace(static_cast<unsigned char>(text[start - 1])) && text[start - 1] != '"' &&
         text[start - 1] != '(')
    --start;
  auto word = to_lower(text.substr(start, pos - start));
  if (word.empty()) return true;
  // Single letters are initials ("J. Smith").
  if (word.size() == 1 && std::isalpha(static_cast<unsigned char>(word[0]))) return false;
  for (auto a : ABBREVIATIONS)
    if (word == a) return false;
  return true;
}

}  // namespace

TagScan parse_start_end_tags(std::string_view text, const std::vector<StartEndTags>& tags, std::optional<size_t> current,
                             size_t index) {
  while (true) {
    if (current) {
      auto end = text.find(tags[*current].second, index);
      if (end == std::string_view::npos) return {current, index};
      index = end + tags[*current].second.size();
      current.reset();
    }
    std::optional<size_t> best;
    size_t best_position = 0;
    for (size_t i = 0; i < tags.size(); ++i) {
      auto position = text.find(tags[i].first, index);
      if (position != std::string_view::npos && (!best || position < best_position)) {
        best = i;
        best_position = position;
      }
    }
    if (!best) return {std::nullopt, index};
    current = best;
    index = best_position + tags[*best].first.size();
  }
}

size_t longest_trailing_partial_match(std::string_view text, const std::vector<std::string>& candidates) {
  size_t longest = 0;
  for (auto& candidate : candidates) {
    if (candidate.empty()) continue;
    for (size_t length = std::min(text.size(), candidate.size() - 1); length > longest; --length) {
      if (text.substr(text.size() - length) == std::string_view(candidate).substr(0, length)) {
        longest = length;
        break;
      }
    }
  }
  return longest;
}

bool is_sentence_ending_punctuation(std::string_view ch) {
  if (ch.size() == 1) return is_latin_ender(ch[0]);
  if (ch == "…") return true;  // ellipsis
  for (auto e : UNAMBIGUOUS_ENDERS)
    if (ch == e) return true;
  return false;
}

std::vector<std::string_view> utf8_chars(std::string_view text) {
  std::vector<std::string_view> out;
  for (size_t i = 0; i < text.size();) {
    auto c = static_cast<unsigned char>(text[i]);
    size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
    len = std::min(len, text.size() - i);
    out.push_back(text.substr(i, len));
    i += len;
  }
  return out;
}

std::string strip_spaces(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && s[b] == ' ') ++b;
  while (e > b && s[e - 1] == ' ') --e;
  return std::string(s.substr(b, e - b));
}

std::string time_now_iso8601() {
  auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
  return std::format("{:%Y-%m-%dT%H:%M:%S}Z", now);
}


size_t match_endofsentence(std::string_view text_in) {
  auto t = text_in;
  while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.remove_suffix(1);
  if (t.empty()) return 0;

  for (size_t i = 0; i < t.size(); ++i) {
    for (auto e : UNAMBIGUOUS_ENDERS) {
      if (t.substr(i, e.size()) == e) return i + e.size();
    }
    char c = t[i];
    if (!is_latin_ender(c)) continue;
    if (c == '.' && !period_ends_sentence(t, i)) continue;
    size_t end = i + 1;
    // Repeated punctuation ("?!", "...") and closing quotes belong to the sentence.
    while (end < t.size() && (is_latin_ender(t[end]) || is_closing(t[end]))) ++end;
    if (end == t.size()) return end;
    if (std::isspace(static_cast<unsigned char>(t[end]))) {
      // A lowercase continuation after a period is usually not a new sentence.
      size_t next = end;
      while (next < t.size() && std::isspace(static_cast<unsigned char>(t[next]))) ++next;
      if (c == '.' && next < t.size() && std::islower(static_cast<unsigned char>(t[next]))) continue;
      return end;
    }
  }
  return 0;
}

namespace {
constexpr char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}

std::string base64_encode(std::string_view data) {
  std::string out;
  out.reserve((data.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < data.size(); i += 3) {
    uint32_t n = (uint8_t(data[i]) << 16) | (uint8_t(data[i + 1]) << 8) | uint8_t(data[i + 2]);
    out += B64[(n >> 18) & 63];
    out += B64[(n >> 12) & 63];
    out += B64[(n >> 6) & 63];
    out += B64[n & 63];
  }
  if (i < data.size()) {
    uint32_t n = uint8_t(data[i]) << 16;
    if (i + 1 < data.size()) n |= uint8_t(data[i + 1]) << 8;
    out += B64[(n >> 18) & 63];
    out += B64[(n >> 12) & 63];
    out += i + 1 < data.size() ? B64[(n >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

std::string base64_decode(std::string_view data) {
  std::array<int, 256> lut;
  lut.fill(-1);
  for (int i = 0; i < 64; ++i) lut[static_cast<uint8_t>(B64[i])] = i;
  lut['-'] = 62;  // URL-safe alphabet too.
  lut['_'] = 63;
  std::string out;
  uint32_t buf = 0;
  int bits = 0;
  for (char c : data) {
    int v = lut[static_cast<uint8_t>(c)];
    if (v < 0) continue;  // padding, whitespace
    buf = (buf << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((buf >> bits) & 0xFF);
    }
  }
  return out;
}

namespace {

std::vector<char32_t> decode_utf8(const std::string& text) {
  std::vector<char32_t> out;
  for (size_t i = 0; i < text.size();) {
    auto c = static_cast<unsigned char>(text[i]);
    int len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
    char32_t cp = len == 1 ? c : c & (0xFF >> (len + 1));
    for (int k = 1; k < len && i + k < text.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
    out.push_back(cp);
    i += len;
  }
  return out;
}

bool is_space(char32_t c) {
  return c == ' ' || (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

// shortcut: punctuation is the ASCII set plus the common CJK and general-punctuation blocks, not the full
// Unicode "P" category; extend if a script needs it.
bool is_punctuation(char32_t c) {
  if (c < 0x80) return std::ispunct(static_cast<int>(c)) != 0;
  return c == 0xA1 || c == 0xA7 || c == 0xAB || c == 0xB6 || c == 0xB7 || c == 0xBB || c == 0xBF ||
         (c >= 0x2010 && c <= 0x2027) || (c >= 0x2030 && c <= 0x205E) || (c >= 0x3001 && c <= 0x3003) ||
         (c >= 0x3008 && c <= 0x3011) || (c >= 0x3014 && c <= 0x301F) || c == 0x3030 || c == 0x30A0 || c == 0x30FB ||
         (c >= 0xFF01 && c <= 0xFF0F && c != 0xFF04 && c != 0xFF0B) || (c >= 0xFF1A && c <= 0xFF1B) ||
         (c >= 0xFF1F && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF3D) || c == 0xFF3F || c == 0xFF5B || c == 0xFF5D ||
         (c >= 0xFF5F && c <= 0xFF65);
}

bool is_cjk_word_char(char32_t c) {
  bool in_range = (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) ||
                  (c >= 0x3040 && c <= 0x30FF) || (c >= 0x31F0 && c <= 0x31FF) || (c >= 0xFF66 && c <= 0xFF9D) ||
                  (c >= 0x20000 && c <= 0x2A6DF) || (c >= 0x2A700 && c <= 0x2EE5F) || (c >= 0x2F800 && c <= 0x2FA1F) ||
                  (c >= 0x30000 && c <= 0x3347F);
  return in_range && !is_punctuation(c);
}

}  // namespace

int count_spoken_words(const std::string& text) {
  int total = 0;
  std::vector<char32_t> token;
  auto flush = [&] {
    if (token.empty()) return;
    bool has_cjk = std::ranges::any_of(token, is_cjk_word_char);
    if (!has_cjk) {
      ++total;
    } else {
      bool in_run = false;
      for (char32_t c : token) {
        if (is_cjk_word_char(c)) {
          ++total;
          in_run = false;
        } else if (is_punctuation(c)) {
          in_run = false;
        } else if (!in_run) {
          ++total;
          in_run = true;
        }
      }
    }
    token.clear();
  };
  for (char32_t c : decode_utf8(text)) {
    if (is_space(c)) flush(); else token.push_back(c);
  }
  flush();
  return total;
}

}  // namespace pipecat
