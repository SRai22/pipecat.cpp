#include "pipecat/audio/resamplers/resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

#include "pipecat/audio/utils.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

double bessel_i0(double x) {
  double sum = 1, term = 1;
  for (int k = 1; k < 30; ++k) {
    term *= (x / (2 * k)) * (x / (2 * k));
    sum += term;
  }
  return sum;
}

constexpr double KAISER_BETA = 8.6;

}  // namespace

StreamResampler::StreamResampler(int half_taps) : half_taps_(half_taps) {}

void StreamResampler::reset() {
  history_.clear();
  position_ = 0;
}

float StreamResampler::sample(double t) const {
  // t is the (fractional) input index of the output sample.
  int center = static_cast<int>(std::floor(t));
  double frac = t - center;
  double width = half_taps_ / cutoff_;
  int lo = center - static_cast<int>(std::ceil(width)) + 1;
  int hi = center + static_cast<int>(std::ceil(width));
  double sum = 0, norm = 0;
  static const double i0_beta = bessel_i0(KAISER_BETA);
  for (int i = lo; i <= hi; ++i) {
    double x = (i - center) - frac;
    double r = x / width;
    if (r <= -1.0 || r >= 1.0) continue;
    double sinc = x == 0 ? 1.0 : std::sin(std::numbers::pi * x * cutoff_) / (std::numbers::pi * x * cutoff_);
    double w = bessel_i0(KAISER_BETA * std::sqrt(1 - r * r)) / i0_beta;
    double coeff = sinc * w;
    float s = (i >= 0 && i < static_cast<int>(history_.size())) ? history_[i] : 0.0f;
    sum += s * coeff;
    norm += coeff;
  }
  return norm != 0 ? static_cast<float>(sum / norm) : 0.0f;
}

std::string StreamResampler::resample(std::string_view audio, int in_rate, int out_rate) {
  if (in_rate == out_rate || in_rate <= 0 || out_rate <= 0) return std::string(audio);
  if (in_rate != in_rate_ || out_rate != out_rate_) {
    reset();
    in_rate_ = in_rate;
    out_rate_ = out_rate;
    // Downsampling needs the filter below the new Nyquist rate.
    cutoff_ = std::min(1.0, static_cast<double>(out_rate) / in_rate) * 0.95;
    // Start with the window's left half as silence so the first output sample
    // can look back.
    history_.assign(static_cast<size_t>(std::ceil(half_taps_ / cutoff_)), 0.0f);
    position_ = static_cast<double>(history_.size());
  }

  auto in = pcm16_to_float(audio);
  history_.insert(history_.end(), in.begin(), in.end());

  double step = static_cast<double>(in_rate) / out_rate;
  double lookahead = std::ceil(half_taps_ / cutoff_);
  std::vector<float> out;
  while (position_ + lookahead < static_cast<double>(history_.size())) {
    out.push_back(sample(position_));
    position_ += step;
  }

  // Drop samples no future output can reach.
  auto keep_from = static_cast<size_t>(std::max(0.0, std::floor(position_ - lookahead)));
  if (keep_from > 0) {
    history_.erase(history_.begin(), history_.begin() + static_cast<long>(keep_from));
    position_ -= static_cast<double>(keep_from);
  }
  return float_to_pcm16(out);
}

std::string StreamResampler::flush() {
  if (in_rate_ == 0 || history_.empty()) return {};
  // Pad with silence so the held samples' outputs can be computed.
  size_t pad = static_cast<size_t>(std::ceil(half_taps_ / cutoff_)) + 1;
  std::string silence(pad * 2, '\0');
  auto out = resample(silence, in_rate_, out_rate_);
  reset();
  in_rate_ = out_rate_ = 0;
  return out;
}

std::string resample_audio(std::string_view audio, int in_rate, int out_rate) {
  StreamResampler r;
  auto out = r.resample(audio, in_rate, out_rate);
  out += r.flush();
  // Keep the expected length: round(n * out / in).
  size_t expected = static_cast<size_t>(std::llround(static_cast<double>(audio.size() / 2) * out_rate / in_rate)) * 2;
  out.resize(std::min(out.size(), expected));
  return out;
}

}  // namespace pipecat
