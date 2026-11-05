// Audio helpers: loudness, volume tracking, PCM conversions.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Integrated loudness (ITU-R BS.1770) of 16-bit mono PCM in LUFS; -inf for silence.
double integrated_loudness(std::string_view pcm, int sample_rate);

/// Loudness of 16-bit PCM normalized to [0, 1] (-110..-10 LUFS).
double calculate_audio_volume(std::string_view pcm, int sample_rate);

double normalize_value(double value, double min_value, double max_value);
double exp_smoothing(double value, double prev_value, double factor);

inline constexpr double VOLUME_WINDOW_SECS = 0.4;

/// Tracks the volume of the most recent VOLUME_WINDOW_SECS of audio.
class AudioVolumeTracker {
 public:
  /// Volume in [0, 1]; 0 until the window holds enough audio.
  double volume();
  void update(std::string_view audio, int sample_rate);
  void reset();

 private:
  int sample_rate_ = 0;
  size_t window_num_bytes_ = 0;
  std::string buffer_;
  double volume_ = 0;
  bool dirty_ = false;
};

/// Converts between 16-bit PCM and floats in [-1, 1].
std::vector<float> pcm16_to_float(std::string_view pcm);
std::string float_to_pcm16(const std::vector<float>& samples);

/// G.711 mu-law and A-law codecs (8-bit <-> 16-bit PCM, same rate).
std::string ulaw_to_pcm16(std::string_view ulaw);
std::string pcm16_to_ulaw(std::string_view pcm);
std::string alaw_to_pcm16(std::string_view alaw);
std::string pcm16_to_alaw(std::string_view pcm);

/// Whether 16-bit PCM is (nearly) silent: no sample beyond `threshold`.
bool is_silence(std::string_view pcm, int threshold = 500);

/// Interleaves two mono 16-bit streams into one stereo stream (shorter one is padded).
std::string interleave_stereo(std::string_view left, std::string_view right);

}  // namespace pipecat
