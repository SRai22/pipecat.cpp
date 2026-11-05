#include "pipecat/expressive/formatter.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

#include "pipecat/utils/logger.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

// A tag holds words, digits and a little punctuation; anything else is text.
bool word_char(unsigned char c) { return std::isalnum(c) || c == '_' || c >= 0x80; }
bool name_char(unsigned char c) { return word_char(c) || c == ' ' || c == '\'' || c == '-' || c == '/'; }
bool content_char(unsigned char c) { return name_char(c) || c == ':'; }

bool is_blank(const std::string& s) {
  return std::ranges::all_of(s, [](unsigned char c) { return std::isspace(c); });
}

std::string ltrim_copy(const std::string& s) {
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return s.substr(i);
}

std::string rtrim_copy(const std::string& s) {
  size_t n = s.size();
  while (n > 0 && std::isspace(static_cast<unsigned char>(s[n - 1]))) --n;
  return s.substr(0, n);
}

/// Spaces and tabs left side by side where a tag stood between two words become one.
std::string collapse_spaces(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if ((s[i] == ' ' || s[i] == '\t') && i + 1 < s.size() && (s[i + 1] == ' ' || s[i + 1] == '\t')) {
      while (i + 1 < s.size() && (s[i + 1] == ' ' || s[i + 1] == '\t')) ++i;
      out += ' ';
    } else {
      out += s[i];
    }
  }
  return out;
}

/// A delivery's name, its words single-spaced.
std::string delivery_name_of(const std::string& text) {
  std::string out;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    size_t j = i;
    while (j < text.size() && !std::isspace(static_cast<unsigned char>(text[j]))) ++j;
    if (j > i) out += (out.empty() ? "" : " ") + text.substr(i, j - i);
    i = j;
  }
  return out;
}

struct Tag {
  enum Kind { Span, Emphasis, Delivery, Bracket } kind = Delivery;
  size_t end = 0;           // One past the tag.
  std::string name;         // Span: its delivery. Delivery / Bracket: the content.
  std::string words;        // Span / Emphasis: the words.
};

bool plain_line(const std::string& s, size_t from, size_t to) {
  return std::none_of(s.begin() + from, s.begin() + to, [](char c) { return c == '<' || c == '>' || c == '\n'; });
}

/// `<<name: words>>`, `<<name>>`, `[[name]]` and `^^words^^` at `i`, or nullopt when the text there isn't a tag.
std::optional<Tag> match_tag(const std::string& t, size_t i) {
  if (t.compare(i, 2, "<<") == 0) {
    size_t close = t.find(">>", i + 2);
    if (close == std::string::npos || !plain_line(t, i + 2, close)) return std::nullopt;
    std::string content = t.substr(i + 2, close - (i + 2));
    // A span names its delivery before its colon, then the words it delivers.
    if (auto colon = content.find(':'); colon != std::string::npos && colon > 0) {
      bool valid_name = std::all_of(content.begin(), content.begin() + colon, [](unsigned char c) { return name_char(c); });
      size_t w = colon + 1;
      while (w < content.size() && (content[w] == ' ' || content[w] == '\t')) ++w;
      if (valid_name && w < content.size()) return Tag{Tag::Span, close + 2, content.substr(0, colon), content.substr(w)};
    }
    if (std::ranges::all_of(content, [](unsigned char c) { return content_char(c); }))
      return Tag{Tag::Delivery, close + 2, content, {}};
    return std::nullopt;
  }
  if (t.compare(i, 2, "[[") == 0) {
    size_t close = t.find("]]", i + 2);
    if (close == std::string::npos) return std::nullopt;
    std::string content = t.substr(i + 2, close - (i + 2));
    if (std::ranges::all_of(content, [](unsigned char c) { return content_char(c); }))
      return Tag{Tag::Bracket, close + 2, content, {}};
    return std::nullopt;
  }
  if (t.compare(i, 2, "^^") == 0) {
    size_t close = t.find("^^", i + 3);
    if (close == std::string::npos || t.find('\n', i + 2) < close) return std::nullopt;
    return Tag{Tag::Emphasis, close + 2, {}, t.substr(i + 2, close - (i + 2))};
  }
  return std::nullopt;
}

std::optional<int> parse_pause(const std::string& content) {
  if (!content.starts_with("pause ")) return std::nullopt;
  int ms = 0;
  auto* begin = content.data() + 6;
  auto* end = content.data() + content.size();
  auto [ptr, ec] = std::from_chars(begin, end, ms);
  if (ec != std::errc() || ptr != end || begin == end) return std::nullopt;
  return ms;
}

bool closing_punctuation(char c) { return c == '.' || c == '!' || c == '?' || c == ';' || c == ',' || c == ':' || c == ')'; }

/// Moves punctuation written after a tag onto the words before it: in "Hi [[laugh]], there." the
/// comma closes "Hi", so the words become "Hi," and " there.", with the sound between them.
std::vector<ExpressionSegment> move_closing_punctuation(const std::vector<ExpressionSegment>& segments) {
  std::vector<ExpressionSegment> moved;
  int words_at = -1;
  bool tag_since_words = false;
  for (auto segment : segments) {
    auto* text = std::get_if<ExpressionText>(&segment);
    if (!text) {
      tag_since_words = true;
      moved.push_back(std::move(segment));
      continue;
    }
    if (text->after_tag) tag_since_words = true;
    if (!is_blank(text->text)) {
      size_t n = 0;
      while (n < text->text.size() && closing_punctuation(text->text[n])) ++n;
      if (n > 0 && words_at >= 0 && tag_since_words) {
        auto& words = std::get<ExpressionText>(moved[words_at]);
        words.text = rtrim_copy(words.text) + text->text.substr(0, n);
        text->text = text->text.substr(n);
      }
      tag_since_words = false;
      if (!is_blank(text->text)) words_at = static_cast<int>(moved.size());
    }
    moved.push_back(std::move(segment));
  }
  return moved;
}

}  // namespace

std::optional<ExpressionCapabilities> ExpressionFormatter::capabilities() const {
  auto adapter = adapter_();
  return adapter ? adapter->capabilities() : std::nullopt;
}

void ExpressionFormatter::reset() { active_delivery_.clear(); }

void ExpressionFormatter::set_delivery(const std::string& content) {
  auto name = delivery_name_of(content);
  active_delivery_.clear();
  if (!name.empty() && name != NEUTRAL_DELIVERY) active_delivery_.push_back(name);
}

void ExpressionFormatter::add_text(std::vector<ExpressionSegment>& segments, const std::string& text, size_t start,
                                   size_t end, bool after_tag) {
  std::string words = text.substr(start, end - start);
  if (end == text.size()) {
    // A tag the unit ended in the middle of is removed, never spoken.
    auto a = words.rfind("<<"), b = words.rfind("[[");
    auto opener = a == std::string::npos ? b : b == std::string::npos ? a : std::max(a, b);
    if (opener != std::string::npos) {
      auto rest = words.substr(opener + 2);
      if (std::ranges::none_of(rest, [](char c) { return c == '<' || c == '>' || c == '[' || c == ']' || c == '\n'; })) {
        logger::warning("Removing an unfinished expression tag: {}", words.substr(opener));
        words.resize(opener);
      }
    }
  }
  // An emphasis that never closed.
  for (size_t pos; (pos = words.find("^^")) != std::string::npos;) words.erase(pos, 2);
  if (!words.empty()) segments.push_back(ExpressionText{words, active_delivery_, {}, after_tag});
}

void ExpressionFormatter::add_span(std::vector<ExpressionSegment>& segments, std::vector<std::string> span,
                                   const std::string& words, const std::vector<std::string>* around, bool after_tag) {
  std::vector<std::string> delivery = around ? *around : active_delivery_;
  if (span.size() == 1 && span[0] == NEUTRAL_DELIVERY) {
    delivery.clear();
    span.clear();
  } else {
    for (auto& name : span)
      if (std::ranges::find(delivery, name) == delivery.end()) delivery.push_back(name);
  }
  size_t position = 0;
  while (true) {
    // `^^B^^` is a span of emphasis, written short, and can stand within another span.
    auto open = words.find("^^", position);
    auto close = open == std::string::npos ? std::string::npos : words.find("^^", open + 3);
    if (open == std::string::npos || close == std::string::npos) break;
    if (open > position) segments.push_back(ExpressionText{words.substr(position, open - position), delivery, span, after_tag});
    auto stressed = span;
    stressed.push_back(EMPHASIS_DELIVERY);
    add_span(segments, stressed, words.substr(open + 2, close - (open + 2)), &delivery, after_tag);
    position = close + 2;
  }
  if (position < words.size()) segments.push_back(ExpressionText{words.substr(position), delivery, span, after_tag});
}

std::vector<ExpressionSegment> ExpressionFormatter::parse(const std::string& text, bool whole) {
  auto response_delivery = active_delivery_;
  if (whole) active_delivery_.clear();

  auto caps = capabilities();
  ExpressionCapabilities declared = caps.value_or(ExpressionCapabilities{});
  std::set<std::string> sounds, deliveries{NEUTRAL_DELIVERY};
  for (auto& t : declared.sounds) sounds.insert(t.name);
  for (auto& t : declared.delivery) deliveries.insert(t.name);
  for (auto& n : universal_sounds())
    if (declared.sound_name(n)) sounds.insert(n);
  for (auto& n : universal_deliveries())
    if (declared.delivery_name(n)) deliveries.insert(n);

  std::vector<ExpressionSegment> segments;
  size_t position = 0;
  bool after_tag = false;
  for (size_t i = 0; i < text.size();) {
    std::optional<Tag> tag;
    if (text[i] == '<' || text[i] == '[' || text[i] == '^') tag = match_tag(text, i);
    if (!tag) {
      ++i;
      continue;
    }
    add_text(segments, text, position, i, after_tag);
    after_tag = true;
    auto written = text.substr(i, tag->end - i);
    if (tag->kind == Tag::Span) {
      add_span(segments, {delivery_name_of(tag->name)}, tag->words, nullptr, true);
    } else if (tag->kind == Tag::Emphasis) {
      add_span(segments, {EMPHASIS_DELIVERY}, tag->words, nullptr, true);
    } else {
      auto content = trim(tag->name);
      if (tag->kind == Tag::Bracket) {
        if (auto ms = parse_pause(content)) {
          segments.push_back(ExpressionPause{*ms});
        } else if (deliveries.contains(content) && !sounds.contains(content)) {
          logger::warning("Reading a delivery written in sound brackets as a delivery: {}", written);
          set_delivery(content);
        } else {
          segments.push_back(ExpressionSound{content});
        }
      } else if (sounds.contains(content) && !deliveries.contains(content)) {
        logger::warning("Reading a sound written in delivery brackets as a sound: {}", written);
        segments.push_back(ExpressionSound{content});
      } else {
        set_delivery(content);
      }
    }
    i = position = tag->end;
  }
  add_text(segments, text, position, text.size(), after_tag);
  if (whole) active_delivery_ = response_delivery;
  return segments;
}

std::string ExpressionFormatter::shown_text(const std::vector<ExpressionSegment>& segments) {
  std::string words;
  for (auto& segment : move_closing_punctuation(segments))
    if (auto* t = std::get_if<ExpressionText>(&segment)) words += t->text;
  return trim(collapse_spaces(words));
}

std::vector<std::string> ExpressionFormatter::performed_delivery(const std::vector<std::string>& delivery,
                                                                 const std::optional<ExpressionCapabilities>& caps) {
  std::vector<std::string> performed;
  for (auto& name : delivery) {
    bool supported = name == EMPHASIS_DELIVERY ? caps && caps->emphasis : caps && caps->delivery_name(name);
    if (supported) {
      performed.push_back(name);
    } else {
      warn_unperformed(name == EMPHASIS_DELIVERY ? "^^emphasis^^" : "<<" + name + ">>");
    }
  }
  return performed;
}

void ExpressionFormatter::warn_unperformed(const std::string& tag) {
  if (unperformed_.insert(tag).second)
    logger::warning("{} can't perform {}, leaving it out of its speech", owner_, tag);
}

std::string ExpressionFormatter::format(const std::vector<ExpressionSegment>& segments) {
  auto caps = capabilities();
  auto adapter = adapter_();
  // Words in the service's own names for the delivery.
  auto service_delivery = [&](const std::vector<std::string>& delivery) {
    std::vector<std::string> out;
    for (auto& name : delivery) {
      auto own = name == EMPHASIS_DELIVERY || !caps ? std::nullopt : caps->delivery_name(name);
      out.push_back(own.value_or(name));
    }
    return out;
  };

  std::string request;
  std::optional<std::vector<std::string>> formatted_delivery;  // The delivery markup last marked.
  std::optional<std::vector<std::string>> last_delivery;
  bool trimmed = false;
  for (auto& segment : move_closing_punctuation(segments)) {
    if (auto* sound = std::get_if<ExpressionSound>(&segment)) {
      if (caps && caps->sound_name(sound->name)) {
        request += adapter->format_sound(*caps->sound_name(sound->name));
      } else {
        warn_unperformed("[[" + sound->name + "]]");
      }
      continue;
    }
    if (auto* pause = std::get_if<ExpressionPause>(&segment)) {
      if (caps && caps->pause_range_ms) {
        auto [shortest, longest] = *caps->pause_range_ms;
        request += adapter->format_pause(std::min(std::max(pause->duration_ms, shortest), longest));
      } else {
        warn_unperformed("[[pause " + std::to_string(pause->duration_ms) + "]]");
      }
      continue;
    }
    auto& words = std::get<ExpressionText>(segment);
    auto delivery = performed_delivery(words.delivery, caps);
    if (is_blank(words.text)) {
      if (trimmed) request += words.text;
      continue;
    }
    // A sentence's request is trimmed at its start; markup marks only where the delivery changes.
    auto text = trimmed ? words.text : ltrim_copy(words.text);
    trimmed = true;
    auto lead = text.substr(0, text.size() - ltrim_copy(text).size());
    auto spoken = service_delivery(delivery);
    request += lead + adapter->format_text(ltrim_copy(text), spoken, formatted_delivery);
    formatted_delivery = spoken;
    last_delivery = spoken;
  }
  if (last_delivery) request += adapter->format_end(*last_delivery);
  return trim(collapse_spaces(request));
}

std::string strip_expression_tags(const std::string& text) {
  ExpressionFormatter parser([] { return std::make_shared<BaseExpressionAdapter>(); }, "strip_expression_tags");
  return ExpressionFormatter::shown_text(parser.parse(text, true));
}

}  // namespace pipecat
