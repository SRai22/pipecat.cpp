// Backchannel detection: while the bot talks, is the user only acknowledging ("mm-hmm") or taking the floor?
#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// What the bot is doing during one 20 ms frame of user audio.
struct BackchannelBotState {
  bool speaking = false;
  /// Seconds since the bot started, since its last pause of 200 ms or more ended, and since it stopped.
  /// The model clips each at 5 s, which is also what "never happened" means.
  double since_onset = 5;
  double since_pause = 5;
  double since_stop = 5;
};

/// The model's verdict on the latest 20 ms of audio.
struct BackchannelPrediction {
  float backchannel = 0;  ///< continuer + assessment
  float floor = 0;        ///< negative + floor_take
  float voice = 0;        ///< user voice activity
};

class BaseBackchannelDetector {
 public:
  static constexpr int SAMPLE_RATE = 16000;
  static constexpr int CHUNK_SAMPLES = 640;  ///< 40 ms
  static constexpr int FRAMES_PER_CHUNK = 2;

  virtual ~BaseBackchannelDetector() = default;
  /// The next CHUNK_SAMPLES of the user's 16 kHz mono audio, in [-1, 1], in stream order.
  virtual BackchannelPrediction predict(const std::vector<float>& chunk,
                                        const std::array<BackchannelBotState, FRAMES_PER_CHUNK>& bot) = 0;
  /// Forgets the audio heard so far.
  virtual void reset() {}
};

/// pipecat-ai/backchannel-detector on ONNX Runtime (English only). The audio must be echo cancelled, or the
/// bot hears itself. Needs the library built with PIPECAT_WITH_ONNXRUNTIME; the constructor throws otherwise.
class BackchannelDetector : public BaseBackchannelDetector {
 public:
  explicit BackchannelDetector(std::optional<std::string> model_path = std::nullopt);
  ~BackchannelDetector() override;

  BackchannelPrediction predict(const std::vector<float>& chunk,
                                const std::array<BackchannelBotState, FRAMES_PER_CHUNK>& bot) override;
  void reset() override;

  /// `$PIPECAT_BACKCHANNEL_MODEL`, else the downloaded model.
  static std::string default_model_path();

 private:
  struct Model;
  std::unique_ptr<Model> model_;
};

}  // namespace pipecat
