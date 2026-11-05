// Sample-rate conversion for 16-bit mono PCM.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class BaseAudioResampler {
 public:
  virtual ~BaseAudioResampler() = default;
  /// Converts a chunk of a continuous stream from `in_rate` to `out_rate`.
  virtual std::string resample(std::string_view audio, int in_rate, int out_rate) = 0;
  /// Returns audio still held for filtering, ending the stream.
  virtual std::string flush() { return {}; }
  virtual void reset() {}
};

/// A streaming windowed-sinc (Kaiser) resampler. It keeps state between
/// chunks, so a stream split into frames converts without clicks at their
/// boundaries. The rates may change between calls; that restarts the stream.
class StreamResampler : public BaseAudioResampler {
 public:
  explicit StreamResampler(int half_taps = 16);
  std::string resample(std::string_view audio, int in_rate, int out_rate) override;
  std::string flush() override;
  void reset() override;

 private:
  float sample(double t) const;

  int half_taps_;
  int in_rate_ = 0;
  int out_rate_ = 0;
  std::vector<float> history_;  ///< Input samples not yet fully consumed.
  double position_ = 0;         ///< Next output position, in input samples relative to history_[0].
  double cutoff_ = 1.0;
};

/// Converts a whole buffer at once (no state).
std::string resample_audio(std::string_view audio, int in_rate, int out_rate);

}  // namespace pipecat
