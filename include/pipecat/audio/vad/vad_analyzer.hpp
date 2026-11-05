// Voice activity detection.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/audio/utils.hpp"
#include "pipecat/audio/vad/vad_params.hpp"
#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

enum class VADState { Quiet = 1, Starting = 2, Speaking = 3, Stopping = 4 };

/// Turns per-window voice confidence into speaking / quiet decisions, using
/// `start_secs` / `stop_secs` of hysteresis and a minimum volume.
///
/// Subclasses implement `num_frames_required()` and `voice_confidence()`.
class VADAnalyzer {
 public:
  explicit VADAnalyzer(std::optional<int> sample_rate = std::nullopt, VADParams params = {});
  virtual ~VADAnalyzer() = default;

  int sample_rate() const { return sample_rate_; }
  int num_channels() const { return 1; }
  const VADParams& params() const { return params_; }

  /// Samples per analysis window.
  virtual int num_frames_required() const = 0;
  /// Voice confidence in [0, 1] for one window of 16-bit mono PCM.
  virtual float voice_confidence(std::string_view buffer) = 0;

  virtual void set_sample_rate(int sample_rate);
  virtual void set_params(const VADParams& params);

  /// Feeds audio and returns the state after it. Runs synchronously; models
  /// are fast enough per window that a thread hop costs more than it saves.
  VADState analyze_audio(std::string_view buffer);

  virtual Awaitable<void> cleanup() { co_return; }

 protected:
  /// The state before the window being scored (for model reset policies).
  VADState vad_state() const { return vad_state_; }

  std::optional<int> init_sample_rate_;
  int sample_rate_ = 0;
  VADParams params_;

 private:
  std::string vad_buffer_;
  AudioVolumeTracker volume_tracker_;
  double prev_volume_ = 0;
  int vad_frames_num_bytes_ = 0;
  int vad_start_frames_ = 0;
  int vad_stop_frames_ = 0;
  int vad_starting_count_ = 0;
  int vad_stopping_count_ = 0;
  VADState vad_state_ = VADState::Quiet;
};

/// A VAD that counts loud audio as voice. No model: confidence is 1 when the
/// window's RMS is above `rms_threshold`, else 0. Useful for tests and as a
/// fallback; prefer SileroVADAnalyzer for real conversations.
class EnergyVADAnalyzer : public VADAnalyzer {
 public:
  explicit EnergyVADAnalyzer(std::optional<int> sample_rate = std::nullopt, VADParams params = {},
                             float rms_threshold = 0.02f);
  int num_frames_required() const override;
  float voice_confidence(std::string_view buffer) override;

 private:
  float rms_threshold_;
};

}  // namespace pipecat
