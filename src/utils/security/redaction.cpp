#include "pipecat/utils/security/redaction.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <regex>
#include <set>
#include <utility>
#include <vector>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

// A name marks a credential when one of its words is one of these, so `x-api-key` and
// `X-Amz-Security-Token` do while `keyterms` and `max_tokens` don't.
const std::set<std::string> kCredentialWords = {
    "apikey", "auth",   "authorization", "cookie", "credential", "credentials", "creds", "jwt", "key",
    "passwd", "password", "pwd",         "secret", "sig",        "signature",   "token", "uploadid"};

// The start of a `name=value` or `name: value` pair (or `:=`, `=>`), the name optionally quoted as in a
// printed dict. An auth scheme ahead of the value is kept. Groups: 1 quote, 2 name, 3 separator, 4 scheme.
// The name must not follow a word character, `.` or `-`: checked by the caller (no lookbehind in std::regex).
const std::regex& pair_start_re() {
  static const std::regex re(
      R"re((["']?)([A-Za-z][\w.-]*)\1(\s*(?::=|=>|[:=])\s*)((?:Bearer|Basic|Token|Api-Token|Key|Digest|AWS4-HMAC-SHA256)\s+)?)re");
  return re;
}

// A pair's value, quoted or running to the next delimiter. A quoted value cut short before its closing
// quote runs to the next delimiter instead; a value already redacted is matched whole.
// Groups: 1 quote, 2 quoted text, 3 opening quote of a bare value, 4 bare value.
const std::regex& value_re() {
  static const std::regex re(R"re((["'])(.*?)\1|(["']?)((?:\[REDACTED\]|[^\s,;&"'}\])\[])+))re");
  return re;
}

const std::regex& known_tokens_re() {
  // Formats after gitleaks' rules for the same credentials, loosened where a looser match costs nothing.
  static const std::regex re(
      R"re(\b(?:sk-[A-Za-z0-9_-]{20,})re"                                      // OpenAI, Anthropic
      R"re(|(?:A3T[A-Z0-9]|AKIA|ASIA|ABIA|ACCA)[A-Z0-9]{16})re"                // AWS access key IDs
      R"re(|ABSK[A-Za-z0-9+/]{109,269}={0,2})re"                               // Bedrock, long-lived
      R"re(|bedrock-api-key-[A-Za-z0-9+/=_-]+)re"                              // Bedrock, short-lived
      R"re(|AIza[0-9A-Za-z_-]{35})re"                                          // Google API keys
      R"re(|gh[pousr]_[A-Za-z0-9]{36,}|github_pat_\w{82,})re"                  // GitHub
      R"re(|xox[abeoprs]-[A-Za-z0-9-]{10,}|xapp-\d-[A-Za-z0-9-]{10,})re"       // Slack
      R"re(|(?:hf|api_org)_[A-Za-z]{34})re"                                    // Hugging Face
      R"re(|pplx-[A-Za-z0-9]{48})re"                                           // Perplexity
      R"re(|SK[0-9a-fA-F]{32})re"                                              // Twilio
      R"re(|eyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]*))re"      // JWTs, signed or not
      // A PEM private key, through its END line or, cut short, the end of the text.
      R"re(|-----BEGIN[ A-Z0-9_-]{0,100}PRIVATE KEY(?: BLOCK)?-----)re"
      R"re((?:[\s\S]*?-----END[ A-Z0-9_-]{0,100}PRIVATE KEY(?: BLOCK)?-----|[\s\S]*))re");
  return re;
}

// Slack webhooks: the path is the secret.
const std::regex& slack_webhook_re() {
  static const std::regex re(R"re((hooks\.slack\.com/(?:services|workflows|triggers)/)[A-Za-z0-9+/]{20,})re");
  return re;
}

const std::regex& url_password_re() {
  static const std::regex re(R"re((\b[a-z][a-z0-9+.-]*://[^\s:/@]+:)[^\s/@]+(?=@))re", std::regex::icase);
  return re;
}

// An exception or warning class name, optionally module-qualified: it names what went wrong, so the text
// after it is the explanation, not a credential.
const std::regex& exception_name_re() {
  static const std::regex re(R"re((?:[a-z_][a-z0-9_]*\.)*[A-Z][A-Za-z0-9]*(?:Error|Exception|Warning))re");
  return re;
}

struct PairStart {
  size_t begin = 0;
  size_t end = 0;
  std::string quote, name, sep, scheme;
};

PairStart to_pair_start(const std::smatch& m, size_t base) {
  return {base + static_cast<size_t>(m.position(0)), base + static_cast<size_t>(m.position(0) + m.length(0)),
          m[1].str(), m[2].str(), m[3].str(), m[4].str()};
}

bool is_name_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-'; }

// The first pair start at or after `pos`; with `anchored`, only one starting exactly at `pos`.
std::optional<PairStart> find_pair_start(const std::string& text, size_t pos, bool anchored = false) {
  while (pos <= text.size()) {
    std::smatch m;
    auto flags = anchored ? std::regex_constants::match_continuous : std::regex_constants::match_default;
    if (pos > 0) flags |= std::regex_constants::match_prev_avail;
    if (!std::regex_search(text.begin() + pos, text.end(), m, pair_start_re(), flags)) return std::nullopt;
    auto start = to_pair_start(m, pos);
    if (anchored || start.begin == 0 || !is_name_char(text[start.begin - 1])) return start;
    pos = start.begin + 1;
  }
  return std::nullopt;
}

bool is_credential_name(const std::string& name) {
  std::string words = std::regex_replace(name, std::regex("([a-z0-9])([A-Z])"), "$1_$2");
  std::transform(words.begin(), words.end(), words.begin(), [](unsigned char c) { return std::tolower(c); });
  std::vector<std::string> parts;
  std::string current;
  for (char c : words) {
    if (c == '-' || c == '_' || c == '.') {
      if (!current.empty()) parts.push_back(std::exchange(current, {}));
    } else {
      current += c;
    }
  }
  if (!current.empty()) parts.push_back(current);
  std::string joined;
  for (auto& p : parts) joined += p;
  if (kCredentialWords.contains(joined)) return true;
  return std::any_of(parts.begin(), parts.end(), [](const std::string& p) { return kCredentialWords.contains(p); });
}

std::string trimmed(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
  return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

bool is_exception_name(const PairStart& s) {
  return s.quote.empty() && s.scheme.empty() && trimmed(s.sep) == ":" && std::regex_match(s.name, exception_name_re());
}

bool masks_value(const PairStart& s) { return is_credential_name(s.name) && !is_exception_name(s); }

std::string redact_pairs(const std::string& text) {
  // Only a credential's value is taken whole. Any other pair's value is read on as ordinary text, so the
  // pairs it holds (`URL: https://...?token=...`) are found in place.
  std::string out;
  size_t pos = 0;
  while (auto start = find_pair_start(text, pos)) {
    std::smatch value;
    bool has_value = masks_value(*start) &&
                     std::regex_search(text.begin() + start->end, text.end(), value, value_re(),
                                       std::regex_constants::match_continuous | std::regex_constants::match_prev_avail);
    size_t value_end = has_value ? start->end + static_cast<size_t>(value.length(0)) : 0;
    // A credential's value that is only the next credential's name, as `token:` is in `api_key: token: abc`,
    // gives way to that credential.
    bool gives_way = false;
    if (has_value) {
      auto following = find_pair_start(text, start->end, true);
      gives_way = following && masks_value(*following) && following->end > value_end;
    }
    if (!has_value || gives_way) {
      out.append(text, pos, start->end - pos);
      pos = start->end;
      continue;
    }
    std::string quote = value[1].matched ? value[1].str() : "";
    out.append(text, pos, start->end - pos);
    out += quote.empty() ? value[3].str() : quote;
    out += kRedacted;
    out += quote;
    pos = value_end;
  }
  out.append(text, pos, std::string::npos);
  return out;
}

}  // namespace

std::string redact_secrets(const std::string& text) {
  // Known formats go first: a PEM key spans lines, and masking its first line as a pair's value would leave
  // the rest unrecognizable.
  auto out = std::regex_replace(text, known_tokens_re(), kRedacted);
  out = std::regex_replace(out, slack_webhook_re(), std::string("$1") + kRedacted);
  out = redact_pairs(out);
  return std::regex_replace(out, url_password_re(), std::string("$1") + kRedacted);
}

}  // namespace pipecat
