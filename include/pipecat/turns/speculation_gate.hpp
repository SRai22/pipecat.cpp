// Holds a speculative bot response until its user turn is confirmed.
#pragma once

#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/frames/frames.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

using GatedFrame = std::pair<FramePtr, FrameDirection>;

enum class SpeculationState {
  Open,      ///< Emitting everything.
  Holding,   ///< Holding a speculative response until it is confirmed.
  Dropping,  ///< Discarding the rest of a withdrawn speculative response.
};

/// Decides which frames of a speculative bot response may be emitted, and when.
///
/// A speculative response answers an eager end of turn, a provisional guess
/// that the user has finished, so it may answer a turn the user never completed.
/// The gate holds what such a response produces from its LLMFullResponseStartFrame
/// onward. A UserStoppedSpeakingFrame releases it (the turn it answers has
/// ended); a UserTurnResponseCancelFrame or an InterruptionFrame discards it.
/// System frames are never held, since they carry those verdicts; held frames
/// keep their order. Uninterruptible frames survive a discard and are emitted.
///
/// The gate also remembers whether the turn has already ended, because a
/// confirmation can arrive before the inference it confirms (system frames
/// overtake queued ones): a response for a turn already over is not held.
///
/// `process()` is synchronous and returns the frames to push, in order, so
/// several tasks can push through it without interleaving a state change.
class SpeculationGate {
 public:
  explicit SpeculationGate(std::string name = "SpeculationGate") : name_(std::move(name)) {}

  SpeculationState state() const { return state_; }
  /// Whether the inference in flight answers a turn that has not been confirmed.
  bool is_speculating() const { return speculating_; }

  /// Notes an inference whose turn may not have ended. Called when the
  /// inference starts, so a turn confirmed before its first frame is accounted for.
  void begin_speculation(bool speculation) { speculating_ = speculation && !turn_ended_; }

  std::vector<GatedFrame> process(const FramePtr& frame, FrameDirection direction);

 private:
  std::vector<GatedFrame> begin();
  std::vector<GatedFrame> release();
  std::vector<GatedFrame> discard();
  std::vector<GatedFrame> drop_held(const char* reason, bool keep_dropping);
  std::vector<GatedFrame> flush();

  std::string name_;
  SpeculationState state_ = SpeculationState::Open;
  bool speculating_ = false;
  bool turn_ended_ = false;
  std::deque<GatedFrame> buffer_;
};

}  // namespace pipecat
