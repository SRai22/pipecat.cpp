// Strategies deciding whether the user's input is muted.
#pragma once

#include <set>
#include <string>

#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Decides from the frames it sees whether user input is muted. Evaluated for
/// every frame the user aggregator receives (except StartFrame, EndFrame and
/// CancelFrame); the user is muted while any strategy says so.
class BaseUserMuteStrategy : public BaseObject {
 public:
  explicit BaseUserMuteStrategy(const char* type_name = "BaseUserMuteStrategy")
      : BaseObject(default_object_name(type_name)) {}

  virtual Awaitable<void> setup(const FrameProcessorSetup& setup) { co_return; }
  /// Returns whether the user is muted after this frame.
  virtual Awaitable<bool> process_frame(FramePtr frame) { co_return false; }
};

/// Mutes the user while the bot speaks.
class AlwaysUserMuteStrategy : public BaseUserMuteStrategy {
 public:
  AlwaysUserMuteStrategy() : BaseUserMuteStrategy("AlwaysUserMuteStrategy") {}
  Awaitable<bool> process_frame(FramePtr frame) override;

 private:
  bool bot_speaking_ = false;
};

/// Mutes the user only during the bot's first speech.
class FirstSpeechUserMuteStrategy : public BaseUserMuteStrategy {
 public:
  FirstSpeechUserMuteStrategy() : BaseUserMuteStrategy("FirstSpeechUserMuteStrategy") {}
  Awaitable<bool> process_frame(FramePtr frame) override;

 private:
  bool bot_speaking_ = false;
  bool first_speech_handled_ = false;
};

/// Mutes the user from the start until the bot completes its first speech,
/// or until that first speech fails before any audio.
class MuteUntilFirstBotCompleteUserMuteStrategy : public BaseUserMuteStrategy {
 public:
  MuteUntilFirstBotCompleteUserMuteStrategy() : BaseUserMuteStrategy("MuteUntilFirstBotCompleteUserMuteStrategy") {}
  Awaitable<bool> process_frame(FramePtr frame) override;

 private:
  bool bot_started_speaking_ = false;
  bool first_speech_handled_ = false;
};

/// Mutes the user while a function call runs.
class FunctionCallUserMuteStrategy : public BaseUserMuteStrategy {
 public:
  FunctionCallUserMuteStrategy() : BaseUserMuteStrategy("FunctionCallUserMuteStrategy") {}
  Awaitable<bool> process_frame(FramePtr frame) override;

 private:
  std::set<std::string> in_progress_;
};

}  // namespace pipecat
