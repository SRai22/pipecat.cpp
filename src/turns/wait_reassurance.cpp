#include "pipecat/turns/wait_reassurance.hpp"

#include <cmath>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

const char* const WAIT_REASSURANCE_INSTRUCTION =
    "While background work you started on the user's behalf is in flight and the conversation has "
    "gone quiet, a developer message beginning \"The user is waiting on background work you started "
    "on their behalf\" will say so. That message asks one thing: to reassure the user, if needed, "
    "that the work is still underway. Answer that message with exactly {mark} to "
    "respond with silence (after any marker your instructions require). Otherwise, say one short "
    "sentence, in your own voice and with wording that varies from previous reassurances about the "
    "same work, that makes clear the work has been going on since the user asked and is "
    "continuing: a \"still\", not a start. Keep it general, naming at most the kind of step under "
    "way, unless the user asked for detail: then name the step, drawing on the notes the work has "
    "produced. Never report a result or a finding, never say the work is done, and ask no "
    "questions and make no offers or promises, not even to keep the user posted. {mark} is only "
    "ever the answer to that message. Whatever the user says, answer them, and when the work "
    "reports back, tell the user, however often you have chosen silence before.";

const char* const WAIT_REASSURANCE_PROMPT =
    "The user is waiting on background work you started on their behalf, and nothing has been said "
    "for about {quiet_secs} seconds. Reassure them, if needed, that the work is still underway. "
    "When deciding what to say (or in some cases, whether to say anything at all), consider the "
    "user's preferences (for example, they may have asked for only the final result of the work "
    "and no progress updates along the way) as well as what would now sound natural and "
    "reassuring in the conversation.";

namespace {

std::string fill(std::string text, const std::string& key, const std::string& value) {
  for (size_t at = 0; (at = text.find(key, at)) != std::string::npos; at += value.size()) text.replace(at, key.size(), value);
  return text;
}

}  // namespace

WaitReassuranceLLMExtension::WaitReassuranceLLMExtension(Options options) : options_(std::move(options)) {}

std::optional<std::string> WaitReassuranceLLMExtension::system_instruction() const {
  return fill(options_.instruction, "{mark}", options_.silent_mark);
}

Awaitable<void> WaitReassuranceLLMExtension::process_frame(FramePtr frame, FrameDirection) {
  if (is<StartFrame>(frame)) {
    co_await push_frame(std::make_shared<UserWaitingTimeoutUpdateFrame>(options_.interval_secs), FrameDirection::Upstream);
  } else if (auto* waiting = frame_cast<UserWaitingFrame>(frame)) {
    auto quiet_secs = std::to_string(static_cast<long long>(std::llround(waiting->quiet_secs)));
    logger::debug("asking the model whether to reassure the user ({}s quiet)", quiet_secs);
    auto content = fill(fill(options_.prompt, "{quiet_secs}", quiet_secs), "{mark}", options_.silent_mark);
    co_await push_frame(std::make_shared<LLMMessagesAppendFrame>(
        boost::json::array{boost::json::object{{"role", "developer"}, {"content", content}}}, true));
  } else if (is<InterruptionFrame>(frame)) {
    reset_reading();
  }
}

Awaitable<std::vector<FramePtr>> WaitReassuranceLLMExtension::filter_push_frame(FramePtr frame, FrameDirection direction) {
  if (is<LLMFullResponseStartFrame>(frame)) {
    reset_reading();
  } else if (auto* t = frame_cast<LLMTextFrame>(frame); t && direction == FrameDirection::Downstream) {
    co_return co_await read_opening(frame, t->text);
  }
  co_return std::vector<FramePtr>{std::move(frame)};
}

Awaitable<std::vector<FramePtr>> WaitReassuranceLLMExtension::read_opening(FramePtr frame, const std::string& text_in) {
  // A silent reply is reported once the mark is read, and the rest is dropped unread. The turn-completion
  // extension sits closer to the service, so a turn marker followed by the mark reads as silent too.
  if (reply_silent_) co_return std::vector<FramePtr>{};
  if (reply_decided_) co_return std::vector<FramePtr>{std::move(frame)};
  bool held = !reply_opening_.empty();
  reply_opening_ += text_in;
  auto first = reply_opening_.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) co_return std::vector<FramePtr>{};
  std::string_view text = std::string_view(reply_opening_).substr(first);
  const std::string& mark = options_.silent_mark;
  if (text.starts_with(mark)) {
    logger::debug("the model chose to say nothing");
    reply_decided_ = reply_silent_ = true;
    auto make = [&] {
      auto f = std::make_shared<LLMMarkerResponseFrame>();
      f->raw = reply_opening_;
      f->marker = mark;
      f->kind = "silent";
      f->markers = {mark};
      return f;
    };
    auto down = make();
    auto up = make();
    down->broadcast_sibling_id = up->id;
    up->broadcast_sibling_id = down->id;
    co_await push_frame(down, FrameDirection::Downstream);
    co_await push_frame(up, FrameDirection::Upstream);
    co_return std::vector<FramePtr>{};
  }
  // The mark so far, with more of it possibly to come.
  if (std::string_view(mark).starts_with(text)) co_return std::vector<FramePtr>{};
  reply_decided_ = true;
  co_return std::vector<FramePtr>{held ? std::make_shared<LLMTextFrame>(reply_opening_) : std::move(frame)};
}

void WaitReassuranceLLMExtension::reset_reading() {
  reply_opening_.clear();
  reply_decided_ = false;
  reply_silent_ = false;
}

}  // namespace pipecat
