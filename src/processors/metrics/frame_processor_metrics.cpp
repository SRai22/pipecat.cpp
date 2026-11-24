#include "pipecat/processors/metrics/frame_processor_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
constexpr double TTFA_MAX_BUFFER_SECONDS = 3.0;
}

std::optional<size_t> detect_speech_onset(const std::string& audio, int sample_rate, int num_channels) {
  constexpr double frame_ms = 10.0, hop_ms = 1.0, threshold_db = -40.0, min_voiced_ms = 50.0;
  if (sample_rate <= 0) return std::nullopt;
  num_channels = std::max(num_channels, 1);
  size_t total = audio.size() / 2;
  size_t n = total / num_channels;
  if (n == 0) return std::nullopt;

  std::vector<float> mono(n);
  for (size_t i = 0; i < n; ++i) {
    float sum = 0;
    for (int c = 0; c < num_channels; ++c) {
      int16_t s;
      std::memcpy(&s, audio.data() + 2 * (i * num_channels + c), 2);
      sum += s;
    }
    mono[i] = sum / num_channels / 32768.0f;
  }

  size_t frame = std::max<size_t>(1, std::lround(sample_rate * frame_ms / 1000));
  size_t hop = std::max<size_t>(1, std::lround(sample_rate * hop_ms / 1000));
  if (n < frame) return std::nullopt;
  double gate = std::pow(10.0, threshold_db / 20.0);
  size_t pad = frame / 2;
  auto at = [&](long long i) { return mono[std::clamp<long long>(i - pad, 0, n - 1)]; };
  size_t padded = n + 2 * pad;
  size_t min_windows = std::max<size_t>(1, std::lround(min_voiced_ms / hop_ms));
  size_t run = 0, w = 0;
  for (size_t start = 0; start + frame <= padded; start += hop, ++w) {
    double mean = 0;
    for (size_t k = 0; k < frame; ++k) mean += at(start + k);
    mean /= frame;
    double energy = 0;
    for (size_t k = 0; k < frame; ++k) {
      double d = at(start + k) - mean;
      energy += d * d;
    }
    if (std::sqrt(energy / frame) > gate) {
      if (++run >= min_windows) return (w - min_windows + 1) * hop;
    } else {
      run = 0;
    }
  }
  return std::nullopt;
}

std::optional<double> FrameProcessorMetrics::ttfb() const {
  if (last_ttfb_time_ > 0) return last_ttfb_time_;
  if (start_ttfb_time_ > 0) return unix_time() - start_ttfb_time_;
  return std::nullopt;
}

void FrameProcessorMetrics::start_ttfb_metrics(std::optional<double> start_time, bool report_only_initial_ttfb) {
  // A response interrupted before its first answer token leaves TTFAT armed; this request measures its own.
  ttfat_active_ = false;
  start_ttfat_time_ = 0;
  if (should_report_ttfb_) {
    start_ttfb_time_ = start_time.value_or(unix_time());
    last_ttfb_time_ = 0;
    should_report_ttfb_ = !report_only_initial_ttfb;
  }
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::stop_ttfb_metrics(std::optional<double> end_time) {
  if (start_ttfb_time_ == 0) return nullptr;
  double end = end_time.value_or(unix_time());
  if (end < start_ttfb_time_) {
    logger::warning("{} TTFB not reported: output predates the start of the measurement by {:.3f}s", processor_,
                    start_ttfb_time_ - end);
    start_ttfb_time_ = 0;
    return nullptr;
  }
  last_ttfb_time_ = end - start_ttfb_time_;
  logger::debug("{} TTFB: {:.3f}s", processor_, last_ttfb_time_);
  auto d = make_data<TTFBMetricsData>();
  d->value = last_ttfb_time_;
  ttfa_active_ = true;
  ttfa_buffer_.clear();
  ttfat_active_ = true;
  start_ttfat_time_ = start_ttfb_time_;
  start_ttfb_time_ = 0;
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::stop_ttfat_metrics(std::optional<double> end_time) {
  if (!ttfat_active_ || start_ttfat_time_ == 0) return nullptr;
  auto d = make_data<TTFATMetricsData>();
  d->ttfat = end_time.value_or(unix_time()) - start_ttfat_time_;
  d->ttfb = last_ttfb_time_;
  d->thinking_time = d->ttfat - last_ttfb_time_;
  logger::debug("{} TTFAT: {:.3f}s ({:.3f}s thinking)", processor_, d->ttfat, d->thinking_time);
  ttfat_active_ = false;
  start_ttfat_time_ = 0;
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::process_ttfa_metrics(const std::string& audio, int sample_rate,
                                                                          int num_channels) {
  if (!ttfa_active_ || sample_rate <= 0) return nullptr;
  ttfa_buffer_ += audio;
  auto onset = detect_speech_onset(ttfa_buffer_, sample_rate, num_channels);
  if (!onset) {
    auto max_bytes = static_cast<size_t>(TTFA_MAX_BUFFER_SECONDS * sample_rate * std::max(num_channels, 1) * 2);
    if (ttfa_buffer_.size() >= max_bytes) {
      ttfa_active_ = false;
      ttfa_buffer_.clear();
    }
    return nullptr;
  }
  double silence = static_cast<double>(*onset) / sample_rate;
  auto d = make_data<TTFAMetricsData>();
  d->ttfa = last_ttfb_time_ + silence;
  d->ttfb = last_ttfb_time_;
  d->leading_silence = silence;
  logger::debug("{} TTFA: {:.3f}s ({:.3f}s leading silence)", processor_, d->ttfa, silence);
  ttfa_active_ = false;
  ttfa_buffer_.clear();
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

void FrameProcessorMetrics::start_processing_metrics(std::optional<double> start_time) {
  start_processing_time_ = start_time.value_or(unix_time());
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::stop_processing_metrics(std::optional<double> end_time) {
  if (start_processing_time_ == 0) return nullptr;
  auto d = make_data<ProcessingMetricsData>();
  d->value = end_time.value_or(unix_time()) - start_processing_time_;
  logger::debug("{} processing time: {:.3f}s", processor_, d->value);
  start_processing_time_ = 0;
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::start_llm_usage_metrics(const LLMTokenUsage& tokens) {
  logger::debug("{} prompt tokens: {}, completion tokens: {}", processor_, tokens.prompt_tokens,
                tokens.completion_tokens);
  auto d = make_data<LLMUsageMetricsData>();
  d->value = tokens;
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::start_stt_usage_metrics(const STTUsage& usage) {
  logger::debug("{} usage audio seconds: {:.3f}", processor_, usage.audio_seconds);
  auto d = make_data<STTUsageMetricsData>();
  d->value = usage;
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::start_tts_usage_metrics(const std::string& text) {
  auto d = make_data<TTSUsageMetricsData>();
  d->value = static_cast<int64_t>(text.size());
  logger::debug("{} usage characters: {}", processor_, d->value);
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

void FrameProcessorMetrics::start_text_aggregation_metrics() { start_text_aggregation_time_ = unix_time(); }

std::shared_ptr<MetricsFrame> FrameProcessorMetrics::stop_text_aggregation_metrics() {
  if (start_text_aggregation_time_ == 0) return nullptr;
  auto d = make_data<TextAggregationMetricsData>();
  d->value = unix_time() - start_text_aggregation_time_;
  start_text_aggregation_time_ = 0;
  return std::make_shared<MetricsFrame>(std::vector<MetricsDataPtr>{d});
}

}  // namespace pipecat
