// Collects TTFB, processing time and usage metrics for a frame processor.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/frames/frames.hpp"
#include "pipecat/metrics/metrics.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class FrameProcessorMetrics {
 public:
  virtual ~FrameProcessorMetrics() = default;

  /// TTFB in seconds: the last measurement, the running one, or nullopt.
  std::optional<double> ttfb() const;

  void set_processor_name(const std::string& name) { processor_ = name; }
  void set_model_name(std::optional<std::string> model) { model_ = std::move(model); }
  const std::string& processor_name() const { return processor_; }

  void start_ttfb_metrics(std::optional<double> start_time, bool report_only_initial_ttfb);
  void cancel_ttfb_metrics() { start_ttfb_time_ = 0; }
  std::shared_ptr<MetricsFrame> stop_ttfb_metrics(std::optional<double> end_time = std::nullopt);
  /// Ends time to first answer token, which runs from the request start that `stop_ttfb_metrics` clears. Only
  /// the first call per measurement takes effect, so every branch that produces an answer can call it.
  std::shared_ptr<MetricsFrame> stop_ttfat_metrics(std::optional<double> end_time = std::nullopt);
  std::shared_ptr<MetricsFrame> process_ttfa_metrics(const std::string& audio, int sample_rate, int num_channels);
  void start_processing_metrics(std::optional<double> start_time = std::nullopt);
  std::shared_ptr<MetricsFrame> stop_processing_metrics(std::optional<double> end_time = std::nullopt);
  std::shared_ptr<MetricsFrame> start_llm_usage_metrics(const LLMTokenUsage& tokens);
  std::shared_ptr<MetricsFrame> start_stt_usage_metrics(const STTUsage& usage);
  std::shared_ptr<MetricsFrame> start_tts_usage_metrics(const std::string& text);
  void start_text_aggregation_metrics();
  std::shared_ptr<MetricsFrame> stop_text_aggregation_metrics();

 private:
  template <typename T>
  std::shared_ptr<T> make_data() const {
    auto d = std::make_shared<T>();
    d->processor = processor_;
    d->model = model_;
    return d;
  }

  std::string processor_;
  std::optional<std::string> model_;
  double start_ttfb_time_ = 0;
  double start_processing_time_ = 0;
  double start_text_aggregation_time_ = 0;
  double last_ttfb_time_ = 0;
  bool should_report_ttfb_ = true;
  bool ttfa_active_ = false;
  std::string ttfa_buffer_;
  bool ttfat_active_ = false;
  double start_ttfat_time_ = 0;
};

/// Index of the first sample of sustained speech in 16-bit PCM, or nullopt.
std::optional<size_t> detect_speech_onset(const std::string& audio, int sample_rate, int num_channels);

}  // namespace pipecat
