// Voice activity detection as a pipeline processor.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/audio/vad/vad_analyzer.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct VADProcessorOptions {
  /// Minimum seconds between `UserSpeakingFrame` broadcasts while speech is detected.
  double speech_activity_period = 0.2;
  /// Forces a speech stop when no audio arrives for this long while speaking (a muted mic).
  /// 0 disables it.
  double audio_idle_timeout = 1.0;
  std::optional<std::string> name;
};

/// Runs a VADAnalyzer on `InputAudioRawFrame`s and broadcasts, in both directions:
///
/// - `VADUserStartedSpeakingFrame` when speech begins,
/// - `VADUserStoppedSpeakingFrame` when it ends,
/// - `UserSpeakingFrame` periodically while speech is detected,
/// - `SpeechControlParamsFrame` with the VAD parameters at start and after each `VADParamsUpdateFrame`.
///
/// Every frame is forwarded first, as the same frame object, and analyzed afterwards, so a processor
/// ahead of this one that rewrites the audio in place (a noise gate) is heard by the VAD and by every
/// processor behind it. Place it right after the input transport (or its audio filters).
///
/// Python's VADProcessor (v1.7.0) broadcasts `UserSpeakingFrame` on every analyzed audio frame while
/// speaking and ignores `speech_activity_period`; this port applies the period, as the user aggregator
/// does.
class VADProcessor : public FrameProcessor {
 public:
  explicit VADProcessor(std::shared_ptr<VADAnalyzer> vad_analyzer, VADProcessorOptions options = {});

  const std::shared_ptr<VADAnalyzer>& vad_analyzer() const { return analyzer_; }
  VADState vad_state() const { return vad_state_; }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> cleanup() override;

 private:
  Awaitable<void> handle_audio(const AudioRawFrame& audio);
  Awaitable<void> audio_idle_handler();
  Awaitable<void> broadcast_stopped();
  Awaitable<void> broadcast_params(VADParams params);

  std::shared_ptr<VADAnalyzer> analyzer_;
  VADProcessorOptions options_;
  VADState vad_state_ = VADState::Quiet;
  double speech_activity_time_ = 0;
  double last_audio_time_ = 0;
  Task audio_idle_task_;
};

}  // namespace pipecat
