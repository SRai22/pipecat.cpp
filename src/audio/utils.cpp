#include "pipecat/audio/utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

struct Biquad {
  double b0, b1, b2, a1, a2;
  double z1 = 0, z2 = 0;
  double process(double x) {
    double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

/// The two K-weighting stages of BS.1770, for any sample rate.
std::pair<Biquad, Biquad> k_weighting(int fs) {
  // High shelf (head effects).
  double f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
  double K = std::tan(std::numbers::pi * f0 / fs);
  double Vh = std::pow(10.0, G / 20.0);
  double Vb = std::pow(Vh, 0.4996667741545416);
  double a0 = 1.0 + K / Q + K * K;
  Biquad shelf{(Vh + Vb * K / Q + K * K) / a0, 2.0 * (K * K - Vh) / a0, (Vh - Vb * K / Q + K * K) / a0,
               2.0 * (K * K - 1.0) / a0, (1.0 - K / Q + K * K) / a0};
  // High pass (RLB).
  f0 = 38.13547087602444;
  Q = 0.5003270373238773;
  K = std::tan(std::numbers::pi * f0 / fs);
  a0 = 1.0 + K / Q + K * K;
  Biquad hp{1.0, -2.0, 1.0, 2.0 * (K * K - 1.0) / a0, (1.0 - K / Q + K * K) / a0};
  return {shelf, hp};
}

}  // namespace

std::vector<float> pcm16_to_float(std::string_view pcm) {
  std::vector<float> out(pcm.size() / 2);
  for (size_t i = 0; i < out.size(); ++i) {
    int16_t s;
    std::memcpy(&s, pcm.data() + 2 * i, 2);
    out[i] = s / 32768.0f;
  }
  return out;
}

std::string float_to_pcm16(const std::vector<float>& samples) {
  std::string out(samples.size() * 2, '\0');
  for (size_t i = 0; i < samples.size(); ++i) {
    auto s = static_cast<int16_t>(std::clamp(samples[i] * 32768.0f, -32768.0f, 32767.0f));
    std::memcpy(out.data() + 2 * i, &s, 2);
  }
  return out;
}

double integrated_loudness(std::string_view pcm, int sample_rate) {
  auto x = pcm16_to_float(pcm);
  size_t block = static_cast<size_t>(0.4 * sample_rate);
  size_t step = static_cast<size_t>(0.1 * sample_rate);
  if (sample_rate <= 0 || x.size() < block || block == 0) return -std::numeric_limits<double>::infinity();

  auto [shelf, hp] = k_weighting(sample_rate);
  std::vector<double> y(x.size());
  for (size_t i = 0; i < x.size(); ++i) y[i] = hp.process(shelf.process(x[i]));

  std::vector<double> z;
  for (size_t start = 0; start + block <= y.size(); start += step) {
    double sum = 0;
    for (size_t i = start; i < start + block; ++i) sum += y[i] * y[i];
    z.push_back(sum / block);
  }
  auto loud = [](double ms) { return -0.691 + 10.0 * std::log10(ms); };
  double sum = 0;
  size_t n = 0;
  for (double v : z)
    if (v > 0 && loud(v) >= -70.0) sum += v, ++n;
  if (n == 0) return -std::numeric_limits<double>::infinity();
  double relative_gate = loud(sum / n) - 10.0;
  sum = 0;
  n = 0;
  for (double v : z)
    if (v > 0 && loud(v) >= -70.0 && loud(v) >= relative_gate) sum += v, ++n;
  if (n == 0) return -std::numeric_limits<double>::infinity();
  return loud(sum / n);
}

double normalize_value(double value, double min_value, double max_value) {
  return std::clamp((value - min_value) / (max_value - min_value), 0.0, 1.0);
}

double exp_smoothing(double value, double prev_value, double factor) { return prev_value + factor * (value - prev_value); }

double calculate_audio_volume(std::string_view pcm, int sample_rate) {
  double level = integrated_loudness(pcm, sample_rate);
  if (std::isinf(level)) return 0.0;
  return normalize_value(level, -110, -10);
}

double AudioVolumeTracker::volume() {
  if (dirty_) {
    volume_ = calculate_audio_volume(buffer_, sample_rate_);
    dirty_ = false;
  }
  return volume_;
}

void AudioVolumeTracker::update(std::string_view audio, int sample_rate) {
  if (sample_rate != sample_rate_) {
    sample_rate_ = sample_rate;
    // Rounded up so the window is never a sample short of a gating block.
    window_num_bytes_ = static_cast<size_t>(std::ceil(VOLUME_WINDOW_SECS * sample_rate)) * 2;
    reset();
  }
  buffer_.append(audio);
  if (buffer_.size() > window_num_bytes_) buffer_.erase(0, buffer_.size() - window_num_bytes_);
  if (buffer_.size() == window_num_bytes_) dirty_ = true;
}

void AudioVolumeTracker::reset() {
  buffer_.clear();
  volume_ = 0;
  dirty_ = false;
}

namespace {

int16_t ulaw_decode(uint8_t u) {
  u = ~u;
  int t = ((u & 0x0F) << 3) + 0x84;
  t <<= (u & 0x70) >> 4;
  return static_cast<int16_t>((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

uint8_t ulaw_encode(int16_t pcm) {
  constexpr int BIAS = 0x84, CLIP = 32635;
  int sign = (pcm >> 8) & 0x80;
  int s = sign ? -static_cast<int>(pcm) : pcm;
  if (s > CLIP) s = CLIP;
  s += BIAS;
  int exponent = 7;
  for (int mask = 0x4000; (s & mask) == 0 && exponent > 0; mask >>= 1) --exponent;
  int mantissa = (s >> (exponent + 3)) & 0x0F;
  return static_cast<uint8_t>(~(sign | (exponent << 4) | mantissa));
}

int16_t alaw_decode(uint8_t a) {
  a ^= 0x55;
  int t = (a & 0x0F) << 4;
  int seg = (a & 0x70) >> 4;
  if (seg == 0) {
    t += 8;
  } else {
    t += 0x108;
    t <<= seg - 1;
  }
  return static_cast<int16_t>((a & 0x80) ? t : -t);
}

uint8_t alaw_encode(int16_t pcm) {
  int sign = pcm >= 0 ? 0x80 : 0;
  int s = pcm >= 0 ? pcm : -static_cast<int>(pcm) - 1;
  if (s > 32767) s = 32767;
  int seg = 0;
  for (int v = s >> 8; v; v >>= 1) ++seg;
  if (seg > 7) seg = 7;
  int mantissa = seg < 2 ? (s >> 4) & 0x0F : (s >> (seg + 3)) & 0x0F;
  return static_cast<uint8_t>((sign | (seg << 4) | mantissa) ^ 0x55);
}

template <typename F>
std::string decode8(std::string_view in, F f) {
  std::string out(in.size() * 2, '\0');
  for (size_t i = 0; i < in.size(); ++i) {
    int16_t s = f(static_cast<uint8_t>(in[i]));
    std::memcpy(out.data() + 2 * i, &s, 2);
  }
  return out;
}

template <typename F>
std::string encode8(std::string_view pcm, F f) {
  std::string out(pcm.size() / 2, '\0');
  for (size_t i = 0; i < out.size(); ++i) {
    int16_t s;
    std::memcpy(&s, pcm.data() + 2 * i, 2);
    out[i] = static_cast<char>(f(s));
  }
  return out;
}

}  // namespace

std::string ulaw_to_pcm16(std::string_view ulaw) { return decode8(ulaw, ulaw_decode); }
std::string pcm16_to_ulaw(std::string_view pcm) { return encode8(pcm, ulaw_encode); }
std::string alaw_to_pcm16(std::string_view alaw) { return decode8(alaw, alaw_decode); }
std::string pcm16_to_alaw(std::string_view pcm) { return encode8(pcm, alaw_encode); }

bool is_silence(std::string_view pcm, int threshold) {
  for (size_t i = 0; i + 1 < pcm.size(); i += 2) {
    int16_t s;
    std::memcpy(&s, pcm.data() + i, 2);
    if (std::abs(static_cast<int>(s)) > threshold) return false;
  }
  return true;
}

std::string interleave_stereo(std::string_view left, std::string_view right) {
  size_t n = std::max(left.size(), right.size()) / 2;
  std::string out(n * 4, '\0');
  for (size_t i = 0; i < n; ++i) {
    if (2 * i + 1 < left.size()) std::memcpy(out.data() + 4 * i, left.data() + 2 * i, 2);
    if (2 * i + 1 < right.size()) std::memcpy(out.data() + 4 * i + 2, right.data() + 2 * i, 2);
  }
  return out;
}

}  // namespace pipecat
