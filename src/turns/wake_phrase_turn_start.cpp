#include "pipecat/turns/wake_phrase_turn_start.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

bool is_ascii(unsigned char c) { return c < 0x80; }

std::string escape_regex(const std::string& word) {
  std::string out;
  for (char c : word) {
    if (std::string_view("^$\\.*+?()[]{}|/").find(c) != std::string_view::npos) out += '\\';
    out += c;
  }
  return out;
}

}  // namespace

std::string WakePhraseUserTurnStartStrategy::strip_punctuation(const std::string& text) {
  std::string out;
  for (unsigned char c : text) {
    if (!is_ascii(c) || std::isalnum(c) || c == '_' || std::isspace(c)) out += static_cast<char>(is_ascii(c) ? std::tolower(c) : c);
  }
  return out;
}

WakePhraseUserTurnStartStrategy::WakePhraseUserTurnStartStrategy(Options options)
    : BaseUserTurnStartStrategy(true, "WakePhraseUserTurnStartStrategy"), options_(std::move(options)) {
  register_event_handler("on_wake_phrase_detected");
  register_event_handler("on_wake_phrase_timeout");
  // The transcript is matched with its punctuation stripped, so the phrases are too.
  for (auto& phrase : options_.phrases) {
    std::istringstream words(strip_punctuation(phrase));
    std::vector<std::string> parts;
    for (std::string w; words >> w;) parts.push_back(std::move(w));
    if (parts.empty()) continue;
    std::string body;
    for (size_t i = 0; i < parts.size(); ++i) body += (i ? "\\s*" : "") + escape_regex(parts[i]);
    // Word boundaries only next to ASCII, as text in unspaced scripts has none between words.
    std::string start = is_ascii(static_cast<unsigned char>(parts.front().front())) ? "\\b" : "";
    std::string end = is_ascii(static_cast<unsigned char>(parts.back().back())) ? "\\b" : "";
    patterns_.push_back({phrase, std::regex(start + body + end, std::regex::ECMAScript | std::regex::icase)});
  }
}

Awaitable<void> WakePhraseUserTurnStartStrategy::setup(const FrameProcessorSetup& setup) {
  co_await BaseUserTurnStrategy::setup(setup);
  if (!timeout_task_) timeout_task_ = create_task(timeout_task_handler(), "wake_phrase_timeout");
}

Awaitable<void> WakePhraseUserTurnStartStrategy::cleanup() {
  co_await BaseUserTurnStrategy::cleanup();
  if (timeout_task_) co_await cancel_task(std::exchange(timeout_task_, nullptr));
}

Awaitable<void> WakePhraseUserTurnStartStrategy::handle_user_turn_started() {
  if (state_ == State::Awake && !options_.single_activation) timeout_event_.set();
  co_return;
}

Awaitable<void> WakePhraseUserTurnStartStrategy::process_frame(FramePtr frame) {
  if (state_ == State::Idle) {
    co_await process_idle(frame);
  } else {
    co_await process_awake(frame);
  }
}

Awaitable<void> WakePhraseUserTurnStartStrategy::process_idle(const FramePtr& frame) {
  // Only final transcriptions are checked. One that does not match has its text cleared, so speech
  // before the wake phrase does not reach the LLM context.
  if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    if (co_await check_wake_phrase(t->text)) {
      co_await report_user_turn_started();
    } else {
      co_await trigger_reset_aggregation();
    }
  }
}

Awaitable<void> WakePhraseUserTurnStartStrategy::process_awake(const FramePtr& frame) {
  if (is_any<VADUserStartedSpeakingFrame, UserStartedSpeakingFrame, ProposedUserStartedSpeakingFrame, TranscriptionFrame>(frame))
    co_await report_user_turn_started();
  if (!options_.single_activation &&
      is_any<UserSpeakingFrame, BotSpeakingFrame, TranscriptionFrame, VADUserStartedSpeakingFrame>(frame))
    timeout_event_.set();
}

Awaitable<bool> WakePhraseUserTurnStartStrategy::check_wake_phrase(const std::string& text) {
  accumulated_text_ += " " + strip_punctuation(text);
  // Capped so it cannot grow without bound.
  if (accumulated_text_.size() > 250) accumulated_text_.erase(0, accumulated_text_.size() - 250);
  for (auto& pattern : patterns_) {
    if (std::regex_search(accumulated_text_, pattern.regex)) {
      logger::debug("{} wake phrase detected: '{}'", name(), pattern.phrase);
      co_await transition_to_awake(pattern.phrase);
      co_return true;
    }
  }
  co_return false;
}

Awaitable<void> WakePhraseUserTurnStartStrategy::transition_to_awake(const std::string& phrase) {
  state_ = State::Awake;
  accumulated_text_.clear();
  timeout_event_.set();
  co_await call_event_handler("on_wake_phrase_detected", phrase);
}

Awaitable<void> WakePhraseUserTurnStartStrategy::transition_to_idle() {
  logger::debug("{} wake phrase timeout, returning to IDLE", name());
  state_ = State::Idle;
  accumulated_text_.clear();
  co_await call_event_handler("on_wake_phrase_timeout");
}

Awaitable<void> WakePhraseUserTurnStartStrategy::timeout_task_handler() {
  while (true) {
    bool timed_out = false;
    try {
      co_await wait_for(timeout_event_.wait(), Seconds(options_.timeout));
      timeout_event_.clear();
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    if (timed_out && state_ == State::Awake) co_await transition_to_idle();
  }
}

}  // namespace pipecat
