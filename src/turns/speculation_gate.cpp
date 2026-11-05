#include "pipecat/turns/speculation_gate.hpp"

#include <algorithm>

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
void append(std::vector<GatedFrame>& out, std::vector<GatedFrame> more) {
  for (auto& f : more) out.push_back(std::move(f));
}
}  // namespace

std::vector<GatedFrame> SpeculationGate::process(const FramePtr& frame, FrameDirection direction) {
  if (direction != FrameDirection::Downstream) return {{frame, direction}};

  if (is<SystemFrame>(frame)) {
    // Emitted before the verdict is applied, so a released response still
    // follows the frame that ended the turn it answers.
    std::vector<GatedFrame> emitted{{frame, direction}};
    if (is_any<UserTurnResponseCancelFrame, InterruptionFrame>(frame)) {
      append(emitted, discard());
    } else if (is<UserStoppedSpeakingFrame>(frame)) {
      append(emitted, release());
    } else if (is<UserStartedSpeakingFrame>(frame)) {
      // The turn is open again: an inference started now answers a turn that may not have ended.
      turn_ended_ = false;
    }
    return emitted;
  }
  if (is<EndFrame>(frame)) {
    // Uninterruptible and awaited by the runner: holding it would hang shutdown.
    auto emitted = discard();
    emitted.emplace_back(frame, direction);
    return emitted;
  }

  std::vector<GatedFrame> emitted;
  if (is<LLMFullResponseStartFrame>(frame)) append(emitted, begin());
  if (state_ == SpeculationState::Holding) {
    buffer_.emplace_back(frame, direction);
  } else if (state_ == SpeculationState::Dropping) {
    if (!frame->interruptible) {
      emitted.emplace_back(frame, direction);  // Not part of the dropped response.
    } else if (is<LLMFullResponseEndFrame>(frame)) {
      state_ = SpeculationState::Open;
    }
  } else {
    emitted.emplace_back(frame, direction);
  }
  return emitted;
}

std::vector<GatedFrame> SpeculationGate::begin() {
  std::vector<GatedFrame> emitted;
  // A new response supersedes one being held or dropped: a withdrawn response may never
  // send its end frame, and nothing of it can still be queued behind this one.
  if (state_ != SpeculationState::Open) emitted = drop_held("superseded by a new response", false);
  if (speculating_) state_ = SpeculationState::Holding;
  return emitted;
}

std::vector<GatedFrame> SpeculationGate::release() {
  // Remembered so an inference arriving after this isn't held: its turn is over.
  turn_ended_ = true;
  speculating_ = false;
  if (state_ != SpeculationState::Holding) return {};
  logger::debug("{}: releasing speculative response ({} frames)", name_, buffer_.size());
  state_ = SpeculationState::Open;
  return flush();
}

std::vector<GatedFrame> SpeculationGate::discard() {
  speculating_ = false;
  return drop_held("withdrawn", true);
}

std::vector<GatedFrame> SpeculationGate::drop_held(const char* reason, bool keep_dropping) {
  if (state_ != SpeculationState::Holding) {
    state_ = SpeculationState::Open;
    return {};
  }
  logger::debug("{}: discarding speculative response ({} frames, {})", name_, buffer_.size(), reason);
  // A response that already ended has no tail left to drop.
  bool complete = std::ranges::any_of(buffer_, [](const GatedFrame& f) { return is<LLMFullResponseEndFrame>(f.first); });
  // Drops the response and keeps what must always be delivered.
  std::erase_if(buffer_, [](const GatedFrame& f) { return f.first->interruptible; });
  state_ = keep_dropping && !complete ? SpeculationState::Dropping : SpeculationState::Open;
  return flush();
}

std::vector<GatedFrame> SpeculationGate::flush() {
  std::vector<GatedFrame> emitted(std::make_move_iterator(buffer_.begin()), std::make_move_iterator(buffer_.end()));
  buffer_.clear();
  return emitted;
}

}  // namespace pipecat
