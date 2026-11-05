// Silero VAD on ONNX Runtime.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/audio/vad/vad_analyzer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Voice activity detection with the Silero VAD v5 model (8kHz or 16kHz).
///
/// Needs the library built with PIPECAT_WITH_ONNXRUNTIME; the constructor
/// throws otherwise. `model_path` defaults to the bundled silero_vad.onnx.
class SileroVADAnalyzer : public VADAnalyzer {
 public:
  explicit SileroVADAnalyzer(std::optional<int> sample_rate = std::nullopt, VADParams params = {},
                             std::optional<std::string> model_path = std::nullopt);
  ~SileroVADAnalyzer() override;

  /// Only 8000 and 16000 Hz are supported; throws otherwise.
  void set_sample_rate(int sample_rate) override;

  int num_frames_required() const override { return sample_rate_ == 8000 ? 256 : 512; }
  float voice_confidence(std::string_view buffer) override;

  /// Path of the bundled model.
  static std::string default_model_path();

 private:
  void maybe_reset_model(float confidence);

  struct Model;
  std::unique_ptr<Model> model_;
  int windows_since_reset_ = 0;
  int low_confidence_windows_ = 0;
};

}  // namespace pipecat
