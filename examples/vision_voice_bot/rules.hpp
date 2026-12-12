// Spoken watch rules for the vision bot: "tell me when someone walks in", "let me know if there are more than 3 chairs".
// Plain C++, no pipecat types, so tests/test_vision_rules.cpp can run it with scripted detections.
//
//   parse()   turns a transcribed sentence into a rule (or "clear the rules"); anything else is an ordinary question.
//   Engine    holds the rules, is shown what the detector found, and says what to announce.
//
// Appear and disappear rules react to a change in how many are in view: with two people always in the picture,
// "tell me when someone walks in" fires when a third arrives. A change counts once it has held for a short while, so one
// flickering box does not trigger speech. The first reading only sets the starting level: nothing fires for what is
// already there.
#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace vision_rules {

using Clock = std::chrono::steady_clock;
using Counts = std::map<std::string, int>;  // detector label (spaces, not underscores) -> how many are in view

struct Rule {
  enum class Kind { Appears, Disappears, AtLeast };
  Kind kind = Kind::Appears;
  std::string label;
  int n = 1;  // AtLeast: how many

  // Tracking state, owned by the Engine.
  std::optional<bool> active;                 // AtLeast: whether the condition held when last settled
  std::optional<int> level;                   // Appears / Disappears: how many were in view when last settled
  int trend = 0;                              // +1 more than `level`, -1 fewer, 0 the same
  int extreme = 0;                            // the least (or most) seen since the trend began
  std::optional<Clock::time_point> since;     // when the reading started to differ from the settled state
  std::optional<Clock::time_point> last_fired;
};

struct Settings {
  double hold_on = 1.0;    // seconds a thing must be in view before it counts as there
  double hold_off = 2.0;   // seconds it must be missing before it counts as gone (detectors drop out for a moment)
  double cooldown = 10.0;  // seconds before the same rule may speak again
  double ttl = 15.0;       // an announcement that could not be said within this long is dropped
  size_t max_rules = 8;
};

// ----------------------------------------------------------------------------------------------- wording

inline std::string plural(const std::string& label) {
  if (label == "person") return "people";
  return label + "s";
}

inline std::string with_article(const std::string& label) {
  const bool vowel = !label.empty() && std::string("aeiou").find(label[0]) != std::string::npos;
  return (vowel ? "an " : "a ") + label;
}

/// "a person appears", "the chair is gone", "there are 3 or more chairs"
inline std::string describe(const Rule& r) {
  switch (r.kind) {
    case Rule::Kind::Appears: return with_article(r.label) + " appears";
    case Rule::Kind::Disappears: return "the " + r.label + " is gone";
    case Rule::Kind::AtLeast: return "there are " + std::to_string(r.n) + " or more " + plural(r.label);
  }
  return {};
}

// ----------------------------------------------------------------------------------------------- parsing

/// The 80 COCO classes the usual detectors report (spaces, not underscores).
inline const std::vector<std::string>& known_labels() {
  static const std::vector<std::string> labels = {
      "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat", "traffic light",
      "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog", "horse", "sheep", "cow", "elephant",
      "bear", "zebra", "giraffe", "backpack", "umbrella", "handbag", "tie", "suitcase", "frisbee", "skis", "snowboard",
      "sports ball", "kite", "baseball bat", "baseball glove", "skateboard", "surfboard", "tennis racket", "bottle",
      "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple", "sandwich", "orange", "broccoli",
      "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch", "potted plant", "bed", "dining table", "toilet",
      "tv", "laptop", "mouse", "remote", "keyboard", "cell phone", "microwave", "oven", "toaster", "sink",
      "refrigerator", "book", "clock", "vase", "scissors", "teddy bear", "hair drier", "toothbrush"};
  return labels;
}

namespace detail {

/// Lower case, letters and digits only, single spaces, with a space at both ends so whole words can be searched for.
inline std::string normalize(const std::string& text) {
  std::string out = " ";
  for (unsigned char c : text) {
    const char ch = std::isalnum(c) ? char(std::tolower(c)) : ' ';
    if (ch == ' ' && out.back() == ' ') continue;
    out += ch;
  }
  if (out.back() != ' ') out += ' ';
  return out;
}

inline bool has(const std::string& s, const std::string& phrase) { return s.find(" " + phrase + " ") != std::string::npos; }

inline bool has_any(const std::string& s, const std::vector<std::string>& phrases) {
  return std::any_of(phrases.begin(), phrases.end(), [&](const std::string& p) { return has(s, p); });
}

/// The words people use for a detector class: spoken word -> label.
inline const std::vector<std::pair<std::string, std::string>>& synonyms() {
  static const std::vector<std::pair<std::string, std::string>> words = {
      {"someone", "person"}, {"somebody", "person"}, {"anyone", "person"}, {"anybody", "person"}, {"people", "person"},
      {"persons", "person"}, {"man", "person"},      {"woman", "person"},   {"child", "person"},   {"kid", "person"},
      {"human", "person"},   {"visitor", "person"},  {"intruder", "person"}, {"phone", "cell phone"},
      {"cellphone", "cell phone"}, {"television", "tv"}, {"monitor", "tv"}, {"sofa", "couch"}, {"bike", "bicycle"},
      {"plant", "potted plant"},   {"table", "dining table"}, {"mug", "cup"}, {"fridge", "refrigerator"}};
  return words;
}

/// The label the sentence is about: the earliest mention (longest on a tie), plural forms included.
inline std::optional<std::string> find_label(const std::string& s) {
  std::vector<std::pair<std::string, std::string>> candidates = synonyms();
  for (const auto& l : known_labels()) candidates.emplace_back(l, l);
  std::optional<std::string> best;
  size_t best_pos = std::string::npos, best_len = 0;
  for (const auto& [word, label] : candidates) {
    for (const char* suffix : {" ", "s ", "es "}) {
      const size_t pos = s.find(" " + word + suffix);
      if (pos == std::string::npos) continue;
      if (pos < best_pos || (pos == best_pos && word.size() > best_len)) {
        best = label;
        best_pos = pos;
        best_len = word.size();
      }
      break;
    }
  }
  return best;
}

inline std::optional<int> as_number(const std::string& w) {
  static const std::vector<std::string> words = {"zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten"};
  for (size_t i = 0; i < words.size(); ++i)
    if (w == words[i]) return int(i);
  if (!w.empty() && w.size() <= 3 && std::all_of(w.begin(), w.end(), [](unsigned char c) { return std::isdigit(c); }))
    return std::stoi(w);
  return std::nullopt;
}

/// "more than 3", "at least 3", "3 or more": how many it takes.
inline std::optional<int> find_count(const std::string& s) {
  std::vector<std::string> w;
  std::istringstream in(s);
  for (std::string t; in >> t;) w.push_back(t);
  for (size_t i = 0; i < w.size(); ++i) {
    auto n = as_number(w[i]);
    if (!n) continue;
    auto prev = [&](size_t back) { return i >= back ? w[i - back] : std::string(); };
    auto next = [&](size_t fwd) { return i + fwd < w.size() ? w[i + fwd] : std::string(); };
    if ((prev(2) == "more" && prev(1) == "than") || prev(1) == "over" || prev(1) == "above") return std::max(*n + 1, 1);
    if ((prev(2) == "at" && prev(1) == "least") || (next(1) == "or" && (next(2) == "more" || next(2) == "above")))
      return std::max(*n, 1);
  }
  return std::nullopt;
}

}  // namespace detail

struct Parsed {
  enum class Type { None, Add, Clear, Unclear };
  Type type = Type::None;
  Rule rule;
};

/// What a transcribed sentence asks for. None means it is an ordinary question for the model.
inline Parsed parse(const std::string& text) {
  using namespace detail;
  const std::string s = normalize(text);
  Parsed out;
  if (has_any(s, {"stop watching", "stop the alerts", "stop alerts", "clear the rules", "clear all rules", "clear rules",
                  "clear the alerts", "clear alerts", "clear all alerts", "cancel the alerts", "cancel alerts", "cancel all",
                  "forget the rules", "stop telling me", "no more alerts"})) {
    out.type = Parsed::Type::Clear;
    return out;
  }
  static const std::vector<std::string> triggers = {
      "tell me when", "tell me if", "let me know when", "let me know if", "warn me when", "warn me if", "alert me when",
      "alert me if", "notify me when", "notify me if", "announce when", "i want to know when", "i want to know if"};
  size_t at = std::string::npos, len = 0;
  for (const auto& t : triggers) {
    const size_t pos = s.find(" " + t + " ");
    if (pos != std::string::npos && pos < at) at = pos, len = t.size();
  }
  if (at == std::string::npos) return out;
  const std::string rest = s.substr(at + len + 1);
  out.type = Parsed::Type::Unclear;
  auto label = find_label(rest);
  if (!label) return out;
  out.rule.label = *label;
  if (auto n = find_count(rest)) {
    out.rule.kind = Rule::Kind::AtLeast;
    out.rule.n = *n;
  } else if (has_any(rest, {"leaves", "leave", "leaving", "disappears", "disappear", "goes away", "go away", "walks out",
                            "walk out", "is gone", "are gone", "gone", "exits", "exit", "walks away", "moves away",
                            "goes out", "no longer", "is missing", "are missing", "missing"})) {
    out.rule.kind = Rule::Kind::Disappears;
  } else {
    out.rule.kind = Rule::Kind::Appears;
  }
  out.type = Parsed::Type::Add;
  return out;
}

// ----------------------------------------------------------------------------------------------- engine

class Engine {
 public:
  explicit Engine(Settings settings = {}) : settings_(settings) {}

  /// Starts watching; the same rule twice is one rule. False when there are too many rules already.
  bool add(Rule rule) {
    std::lock_guard lock(mutex_);
    rule.active.reset(), rule.level.reset(), rule.since.reset(), rule.last_fired.reset();
    rule.trend = rule.extreme = 0;
    for (const auto& r : rules_)
      if (r.kind == rule.kind && r.label == rule.label && r.n == rule.n) return true;
    if (rules_.size() >= settings_.max_rules) return false;
    rules_.push_back(std::move(rule));
    return true;
  }

  /// Forgets every rule and pending announcement; how many rules there were.
  size_t clear() {
    std::lock_guard lock(mutex_);
    const size_t n = rules_.size();
    rules_.clear();
    alerts_.clear();
    return n;
  }

  size_t size() const {
    std::lock_guard lock(mutex_);
    return rules_.size();
  }

  /// Shows the engine what the detector found in the newest frame.
  void observe(const Counts& counts, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    for (auto& r : rules_) {
      auto it = counts.find(r.label);
      const int count = it == counts.end() ? 0 : it->second;
      if (r.kind == Rule::Kind::AtLeast)
        track_threshold(r, count, now);
      else
        track_level(r, count, now);
    }
    drop_stale(now);
  }

  /// What to say now, and forget it. Announcements older than the time limit are dropped, not spoken late.
  std::vector<std::string> take_alerts(Clock::time_point now) {
    std::lock_guard lock(mutex_);
    drop_stale(now);
    std::vector<std::string> out;
    for (auto& a : alerts_) out.push_back(std::move(a.text));
    alerts_.clear();
    return out;
  }

 private:
  struct Alert {
    std::string text;
    Clock::time_point at;
  };

  static std::string capitalized(std::string s) {
    if (!s.empty()) s[0] = char(std::toupper((unsigned char)s[0]));
    return s;
  }

  static double secs(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

  /// "At least n": fires when the count reaches n and has stayed there.
  void track_threshold(Rule& r, int count, Clock::time_point now) {
    const bool holds = count >= r.n;
    if (!r.active) {
      r.active = holds;  // the starting state: nothing to announce yet
      return;
    }
    if (holds == *r.active) {
      r.since.reset();
      return;
    }
    if (!r.since) r.since = now;
    if (secs(now - *r.since) < (holds ? settings_.hold_on : settings_.hold_off)) return;
    r.active = holds;
    r.since.reset();
    if (holds) fire(r, count, now);
  }

  /// Appears / Disappears: follows how many are in view. A change that holds becomes the new level; the rule speaks
  /// when it goes the way the rule watches (up for appear, down for disappear). The level takes the least change seen
  /// while it lasted, so a count that wobbles 3, 4, 3 settles on 3.
  void track_level(Rule& r, int count, Clock::time_point now) {
    if (!r.level) {
      r.level = count;
      return;
    }
    const int dir = count > *r.level ? 1 : count < *r.level ? -1 : 0;
    if (dir != r.trend) {
      r.trend = dir;
      r.since.reset();
    }
    if (dir == 0) return;
    if (!r.since) {
      r.since = now;
      r.extreme = count;
    }
    r.extreme = dir > 0 ? std::min(r.extreme, count) : std::max(r.extreme, count);
    if (secs(now - *r.since) < (dir > 0 ? settings_.hold_on : settings_.hold_off)) return;
    r.level = r.extreme;
    r.since.reset();
    r.trend = 0;
    if (dir > 0 ? r.kind == Rule::Kind::Appears : r.kind == Rule::Kind::Disappears) fire(r, *r.level, now);
  }

  void fire(Rule& r, int count, Clock::time_point now) {
    if (r.last_fired && secs(now - *r.last_fired) < settings_.cooldown) return;
    r.last_fired = now;
    alerts_.push_back({announcement(r, count), now});
  }

  /// `count` is how many are in view now.
  static std::string announcement(const Rule& r, int count) {
    switch (r.kind) {
      case Rule::Kind::Appears: return capitalized(with_article(r.label) + " just appeared.");
      case Rule::Kind::Disappears: return count == 0 ? "The " + r.label + " is gone." : capitalized(with_article(r.label) + " left.");
      case Rule::Kind::AtLeast: return "I can see " + std::to_string(count) + " " + (count == 1 ? r.label : plural(r.label)) + " now.";
    }
    return {};
  }

  void drop_stale(Clock::time_point now) {
    while (!alerts_.empty() && secs(now - alerts_.front().at) > settings_.ttl) alerts_.pop_front();
    while (alerts_.size() > 8) alerts_.pop_front();
  }

  Settings settings_;
  mutable std::mutex mutex_;
  std::vector<Rule> rules_;
  std::deque<Alert> alerts_;
};

/// What the bot says back when a rule is set, cleared or not understood.
inline std::string reply_for(const Parsed& p, size_t cleared) {
  switch (p.type) {
    case Parsed::Type::Add: return "OK, I'll tell you when " + describe(p.rule) + ".";
    case Parsed::Type::Clear: return cleared ? "OK, I stopped watching." : "I wasn't watching for anything.";
    case Parsed::Type::Unclear:
      return "Which object should I watch for? I know the usual ones, like people, chairs, cups and laptops.";
    case Parsed::Type::None: break;
  }
  return {};
}

}  // namespace vision_rules
