// Turn analyzers: decide from audio when the user has finished their turn.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/metrics/metrics.hpp"
#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

enum class EndOfTurnState {
  Complete,    ///< The user finished their turn.
  Incomplete,  ///< The user is still speaking or may continue.
};

class BaseTurnAnalyzer {
 public:
  explicit BaseTurnAnalyzer(std::optional<int> sample_rate = std::nullopt) : init_sample_rate_(sample_rate) {}
  virtual ~BaseTurnAnalyzer() = default;

  int sample_rate() const { return sample_rate_; }
  /// A rate given at construction wins over the pipeline's.
  void set_sample_rate(int sample_rate) { sample_rate_ = init_sample_rate_.value_or(sample_rate); }

  virtual bool speech_triggered() const = 0;
  /// Appends audio with VAD's verdict. Returns Complete only when the analyzer decides on its own
  /// (e.g. after the silence timeout).
  virtual EndOfTurnState append_audio(std::string_view audio, bool is_speech) = 0;
  /// Judges the audio gathered so far.
  virtual Awaitable<std::pair<EndOfTurnState, MetricsDataPtr>> analyze_end_of_turn() = 0;
  /// VAD's start delay: the analyzer keeps that much extra audio before the speech.
  virtual void update_vad_start_secs(double vad_start_secs) {}
  virtual void clear() = 0;
  virtual Awaitable<void> cleanup() { co_return; }

 protected:
  std::optional<int> init_sample_rate_;
  int sample_rate_ = 0;
};

struct SmartTurnParams {
  /// Silence after which the turn ends even if the model says incomplete.
  double stop_secs = 3.0;
  /// Audio kept from before the speech starts.
  double pre_speech_ms = 500;
  /// The model sees at most this much of the turn (its end).
  double max_duration_secs = 8.0;
};

/// A model's verdict: probability that the turn is complete.
struct SmartTurnPrediction {
  bool complete = false;
  double probability = 0;
};

/// Buffers the user's audio and asks a model whether the turn is complete.
/// Subclasses implement `predict_endpoint()` on mono float audio in [-1, 1]
/// at `sample_rate()`; it runs on a worker thread.
class BaseSmartTurn : public BaseTurnAnalyzer {
 public:
  explicit BaseSmartTurn(std::optional<int> sample_rate = std::nullopt, SmartTurnParams params = {});

  bool speech_triggered() const override { return speech_triggered_; }
  const SmartTurnParams& params() const { return params_; }

  EndOfTurnState append_audio(std::string_view audio, bool is_speech) override;
  Awaitable<std::pair<EndOfTurnState, MetricsDataPtr>> analyze_end_of_turn() override;
  void update_vad_start_secs(double vad_start_secs) override { vad_start_secs_ = vad_start_secs; }
  void clear() override { reset(EndOfTurnState::Complete); }

 protected:
  virtual SmartTurnPrediction predict_endpoint(const std::vector<float>& audio) = 0;

 private:
  struct Chunk {
    double time;
    std::vector<int16_t> samples;
  };
  struct Segment {
    EndOfTurnState state = EndOfTurnState::Incomplete;
    MetricsDataPtr metrics;
  };

  void reset(EndOfTurnState state);
  Segment process_speech_segment(const std::vector<Chunk>& buffer, double speech_start_time);

  SmartTurnParams params_;
  std::vector<Chunk> buffer_;
  bool speech_triggered_ = false;
  double silence_ms_ = 0;
  double speech_start_time_ = 0;
  double vad_start_secs_ = 0;
};

/// Log-mel features the Whisper-based model takes: shape (80, 800) for 8 s of
/// 16 kHz audio, row-major (mel bin major). Shorter audio is zero-padded at the end.
std::vector<float> compute_whisper_log_mel_features(const std::vector<float>& audio);

/// Smart Turn v3 (ONNX). Needs the library built with PIPECAT_WITH_ONNXRUNTIME;
/// the constructor throws otherwise. `model_path` defaults to the bundled model.
class LocalSmartTurnAnalyzerV3 : public BaseSmartTurn {
 public:
  explicit LocalSmartTurnAnalyzerV3(std::optional<std::string> model_path = std::nullopt, int cpu_count = 1,
                                    std::optional<int> sample_rate = std::nullopt, SmartTurnParams params = {});
  ~LocalSmartTurnAnalyzerV3() override;

  static std::string default_model_path();

 protected:
  SmartTurnPrediction predict_endpoint(const std::vector<float>& audio) override;

 private:
  struct Model;
  std::unique_ptr<Model> model_;
};

}  // namespace pipecat
