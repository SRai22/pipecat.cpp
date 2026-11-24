#include "pipecat/utils/text/strip_markdown.hpp"

#include <algorithm>
#include <functional>
#include <regex>
#include <vector>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

// Stand-ins while the rules run: an asterisk that is content, and the brackets around the index of a code
// span held aside. Control characters, which text for speech does not contain.
constexpr char kStar = '\x01';
constexpr char kCodeOpen = '\x02';
constexpr char kCodeClose = '\x03';

std::string replace(const std::string& text, const char* pattern, const char* format) {
  return std::regex_replace(text, std::regex(pattern), format);
}

// Applies `pattern` to each line on its own, so ^ and $ anchor at line boundaries (std::regex has no
// portable multiline mode). With `drop_line`, a line replaced by nothing is removed with its newline.
std::string replace_per_line(const std::string& text, const char* pattern, const char* format,
                             bool drop_line = false) {
  const std::regex re(pattern);
  std::string out;
  for (size_t start = 0;;) {
    size_t nl = text.find('\n', start);
    const bool last = nl == std::string::npos;
    std::string line = text.substr(start, last ? std::string::npos : nl - start);
    std::string replaced = std::regex_replace(line, re, format);
    const bool dropped = drop_line && replaced.empty() && !line.empty() && !last;
    if (!dropped) out += replaced;
    if (!last && !dropped) out += '\n';
    if (last) break;
    start = nl + 1;
  }
  return out;
}

std::string replace_with(const std::string& text, const std::regex& re,
                         const std::function<std::string(const std::smatch&)>& fn) {
  std::string out;
  auto last = text.cbegin();
  for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it) {
    out.append(last, text.cbegin() + it->position(0));
    out += fn(*it);
    last = text.cbegin() + it->position(0) + it->length(0);
  }
  out.append(last, text.cend());
  return out;
}

// Holds the payload of each inline code span (a run of one or two backticks, closed by an equally long
// run) aside, so Markdown-like text inside it stays verbatim. A longer run is not a delimiter.
std::string hold_code_spans(const std::string& text, std::vector<std::string>& codes) {
  auto run_at = [&](size_t i) {
    size_t n = 0;
    while (i + n < text.size() && text[i + n] == '`') ++n;
    return n;
  };
  std::string out;
  for (size_t i = 0; i < text.size();) {
    if (text[i] != '`') {
      out += text[i++];
      continue;
    }
    size_t n = run_at(i);
    size_t close = std::string::npos;
    if (n <= 2) {
      for (size_t j = i + n + 1; j < text.size();) {
        if (text[j] != '`') {
          ++j;
          continue;
        }
        size_t m = run_at(j);
        if (m == n && text[j - 1] != '`') {
          close = j;
          break;
        }
        j += m;
      }
    }
    if (close == std::string::npos) {
      out.append(text, i, n);
    } else {
      codes.push_back(text.substr(i + n, close - i - n));
      out += kCodeOpen + std::to_string(codes.size() - 1) + kCodeClose;
      n = close + n - i;
    }
    i += n;
  }
  return out;
}

}  // namespace

std::string strip_markdown(std::string text, bool strip_urls) {
  // Fenced code blocks (``` or ~~~)
  text = replace(text, R"(```[\s\S]*?```)", "");
  text = replace(text, R"(~~~[\s\S]*?~~~)", "");
  std::vector<std::string> codes;
  text = hold_code_spans(text, codes);
  // Images and links keep their alt text or label. The label may hold one level of brackets and the URL
  // one of parentheses; a URL with an unbalanced parenthesis ends at the first ")".
  if (strip_urls)
    text = replace(text, R"(!?\[((?:[^\[\]]|\[[^\[\]]*\])*)\](?:\((?:[^()]|\([^()]*\))*\)|\([^)]*\)))", "$1");
  // Strikethrough, with the space before it so the words around it still join.
  text = replace(text, R"([ \t]?~~(?=\S).*?\S~~)", "");
  // Horizontal rules, before list bullets so a spaced one isn't taken for an item.
  text = replace_per_line(text, R"(^[ \t]*([-*_])(?:[ \t]*\1){2,}[ \t]*$)", "", true);
  // List bullets at any indent, since nested items are indented.
  text = replace_per_line(text, R"(^([ \t]*)[-+*][ \t]+(?=\S))", "$1");
  // Content asterisks: escaped, or between digits.
  text = replace_with(text, std::regex(R"(\\\*|(\d)(\*+)(?=\d))"), [](const std::smatch& m) {
    if (m[1].matched) return m[1].str() + std::string(m[2].length(), kStar);
    return std::string(1, kStar);
  });
  text = replace(text, R"(\*{3}(.+?)\*{3})", "$1");
  text = replace(text, "_{3}(.+?)_{3}", "$1");
  text = replace(text, R"(\*{2}(.+?)\*{2})", "$1");
  text = replace(text, "_{2}(.+?)_{2}", "$1");
  // Italic: the markers hug the text, so a standalone asterisk is not an opener or a closer.
  text = replace(text, R"(\*(?=\S)(.*?\S)\*)", "$1");
  text = replace(text, R"(\b_(.+?)_\b)", "$1");
  text = replace_per_line(text, R"(^#{1,6}\s+)", "");
  text = replace_per_line(text, R"(^>\s?)", "");
  std::replace(text.begin(), text.end(), kStar, '*');
  return replace_with(text, std::regex("\x02([0-9]+)\x03"),
                      [&](const std::smatch& m) { return codes[std::stoul(m[1].str())]; });
}

TextTransform strip_markdown_transform(bool strip_urls) {
  return [strip_urls](std::string text, std::string) -> Awaitable<std::string> {
    co_return strip_markdown(std::move(text), strip_urls);
  };
}

}  // namespace pipecat
