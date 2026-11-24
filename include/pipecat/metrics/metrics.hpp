// Metrics data models.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <boost/json.hpp>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct MetricsData {
  std::string processor;
  std::optional<std::string> model;
  virtual ~MetricsData() = default;
  /// The key RTVI groups this metric under ("ttfb", "processing", ...).
  virtual const char* type_name() const = 0;
  virtual boost::json::object to_json() const;
};
using MetricsDataPtr = std::shared_ptr<MetricsData>;

struct TTFBMetricsData : MetricsData {
  double value = 0;
  const char* type_name() const override { return "ttfb"; }
  boost::json::object to_json() const override;
};

struct TTFAMetricsData : MetricsData {
  double ttfa = 0, ttfb = 0, leading_silence = 0;
  const char* type_name() const override { return "ttfa"; }
  boost::json::object to_json() const override;
};

/// Time to first answer token: the time from an LLM request to the first token of the answer the caller sees,
/// `ttfb` plus any reasoning the model streamed first.
struct TTFATMetricsData : MetricsData {
  double ttfat = 0;          ///< Seconds (`ttfb` plus `thinking_time`).
  double ttfb = 0;           ///< The time to first byte it builds on, repeated for convenience.
  double thinking_time = 0;  ///< Seconds between the model's first output and the first answer token.
  const char* type_name() const override { return "ttfat"; }
  boost::json::object to_json() const override;
};

struct ProcessingMetricsData : MetricsData {
  double value = 0;
  const char* type_name() const override { return "processing"; }
  boost::json::object to_json() const override;
};

struct TurnMetricsData : MetricsData {
  bool is_complete = false;
  double probability = 0;
  double e2e_processing_time_ms = 0;
  const char* type_name() const override { return "smart_turn"; }
  boost::json::object to_json() const override;
};

struct LLMTokenUsage {
  int64_t prompt_tokens = 0;
  int64_t completion_tokens = 0;
  int64_t total_tokens = 0;
  std::optional<int64_t> cache_read_input_tokens;
  std::optional<int64_t> cache_creation_input_tokens;
  std::optional<int64_t> reasoning_tokens;
  std::optional<int64_t> input_audio_tokens;
  std::optional<int64_t> output_audio_tokens;
  std::optional<int64_t> cache_read_input_audio_tokens;
};

struct LLMUsageMetricsData : MetricsData {
  LLMTokenUsage value;
  const char* type_name() const override { return "llm_usage"; }
  boost::json::object to_json() const override;
};

struct STTUsage {
  double audio_seconds = 0;
};

struct STTUsageMetricsData : MetricsData {
  STTUsage value;
  const char* type_name() const override { return "stt_usage"; }
  boost::json::object to_json() const override;
};

struct TTSUsageMetricsData : MetricsData {
  int64_t value = 0;
  const char* type_name() const override { return "tts_usage"; }
  boost::json::object to_json() const override;
};

struct TextAggregationMetricsData : MetricsData {
  double value = 0;
  const char* type_name() const override { return "text_aggregation"; }
  boost::json::object to_json() const override;
};

}  // namespace pipecat
