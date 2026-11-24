// The LLM extension that has the model say a brief word while the user waits on background work.
#pragma once

#include <string>

#include "pipecat/services/llm_extension.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// What the model answers with to say nothing (U+2205).
inline constexpr const char* WAIT_REASSURANCE_SILENT_MARK = "\xE2\x88\x85";
/// Standing guidance, composed into the system instruction. `{mark}` is the silent mark.
extern const char* const WAIT_REASSURANCE_INSTRUCTION;
/// The developer message appended each time the user has waited quietly. `{quiet_secs}` is how long
/// nothing has been said; `{mark}` is the silent mark. Its opening is what the instruction names it by.
extern const char* const WAIT_REASSURANCE_PROMPT;

/// A brief remark from the LLM, in its own words, while the user waits on background work (what a
/// `BackgroundWorkStartedFrame` announced, such as an asynchronous function call).
///
/// Once nothing has been said for `interval_secs` with such work in progress, the user aggregator
/// broadcasts a `UserWaitingFrame`; on it the extension appends `prompt` as a developer message and runs
/// the LLM. The model decides what to say, or answers with `silent_mark` to say nothing. A reply opening
/// with the mark is dropped unspoken, reaching neither TTS nor the context, and is reported as an
/// `LLMMarkerResponseFrame` of kind "silent", on which the user aggregator starts the interval over.
///
/// At start the extension sets the user aggregator's waiting timeout to `interval_secs`. It belongs on a
/// text LLM: a speech-to-speech service's audio carries no mark to read.
class WaitReassuranceLLMExtension : public LLMExtension {
 public:
  struct Options {
    double interval_secs = 10.0;
    /// Templates: `{mark}` (and `{quiet_secs}` in the prompt) are replaced.
    std::string instruction = WAIT_REASSURANCE_INSTRUCTION;
    std::string prompt = WAIT_REASSURANCE_PROMPT;
    std::string silent_mark = WAIT_REASSURANCE_SILENT_MARK;
  };

  WaitReassuranceLLMExtension() : WaitReassuranceLLMExtension(Options{}) {}
  explicit WaitReassuranceLLMExtension(Options options);

  std::optional<std::string> system_instruction() const override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<std::vector<FramePtr>> filter_push_frame(FramePtr frame, FrameDirection direction) override;

 private:
  Awaitable<std::vector<FramePtr>> read_opening(FramePtr frame, const std::string& text);
  void reset_reading();

  Options options_;
  /// The reply being read for the silent mark: its text so far, held until the first character decides it.
  std::string reply_opening_;
  bool reply_decided_ = false;
  bool reply_silent_ = false;
};

}  // namespace pipecat
