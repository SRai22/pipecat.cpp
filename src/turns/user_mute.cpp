#include "pipecat/turns/user_mute.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

Awaitable<bool> AlwaysUserMuteStrategy::process_frame(FramePtr frame) {
  if (is<BotStartedSpeakingFrame>(frame)) {
    bot_speaking_ = true;
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_speaking_ = false;
  }
  co_return bot_speaking_;
}

Awaitable<bool> FirstSpeechUserMuteStrategy::process_frame(FramePtr frame) {
  if (is<BotStartedSpeakingFrame>(frame)) {
    bot_speaking_ = true;
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_speaking_ = false;
    first_speech_handled_ = true;
  }
  co_return bot_speaking_ && !first_speech_handled_;
}

Awaitable<bool> MuteUntilFirstBotCompleteUserMuteStrategy::process_frame(FramePtr frame) {
  if (is<BotStartedSpeakingFrame>(frame)) {
    bot_started_speaking_ = true;
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    first_speech_handled_ = true;
  } else if (auto* error = frame_cast<ErrorFrame>(frame)) {
    // An error before any audio means no BotStoppedSpeakingFrame will come, and a
    // muted user can't prompt another turn; release the mute.
    if (!bot_started_speaking_ && !first_speech_handled_) {
      logger::warning("{}: releasing the user mute without the bot having completed its first speech: {}", name(),
                      error->error);
      first_speech_handled_ = true;
    }
  }
  co_return !first_speech_handled_;
}

Awaitable<bool> FunctionCallUserMuteStrategy::process_frame(FramePtr frame) {
  if (auto* started = frame_cast<FunctionCallsStartedFrame>(frame)) {
    for (auto& call : started->function_calls) in_progress_.insert(call.tool_call_id);
  } else if (auto* cancel = frame_cast<FunctionCallCancelFrame>(frame)) {
    in_progress_.erase(cancel->tool_call_id);
  } else if (auto* result = frame_cast<FunctionCallResultFrame>(frame)) {
    // Ids may be untracked here (built-in cancel tool, intermediate async results).
    in_progress_.erase(result->tool_call_id);
  }
  co_return !in_progress_.empty();
}

}  // namespace pipecat
