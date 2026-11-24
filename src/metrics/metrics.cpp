#include "pipecat/metrics/metrics.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

json::object MetricsData::to_json() const {
  json::object o{{"processor", processor}};
  if (model) o["model"] = *model;
  return o;
}

json::object TTFBMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["value"] = value;
  return o;
}

json::object TTFAMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["ttfa"] = ttfa;
  o["ttfb"] = ttfb;
  o["leading_silence"] = leading_silence;
  return o;
}

json::object TTFATMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["ttfat"] = ttfat;
  o["ttfb"] = ttfb;
  o["thinking_time"] = thinking_time;
  return o;
}

json::object ProcessingMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["value"] = value;
  return o;
}

json::object LLMUsageMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  json::object v{{"prompt_tokens", value.prompt_tokens},
                 {"completion_tokens", value.completion_tokens},
                 {"total_tokens", value.total_tokens}};
  if (value.cache_read_input_tokens) v["cache_read_input_tokens"] = *value.cache_read_input_tokens;
  if (value.cache_creation_input_tokens) v["cache_creation_input_tokens"] = *value.cache_creation_input_tokens;
  if (value.reasoning_tokens) v["reasoning_tokens"] = *value.reasoning_tokens;
  o["value"] = std::move(v);
  return o;
}

json::object STTUsageMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["value"] = json::object{{"audio_seconds", value.audio_seconds}};
  return o;
}

json::object TTSUsageMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["value"] = value;
  return o;
}

json::object TextAggregationMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["value"] = value;
  return o;
}

json::object TurnMetricsData::to_json() const {
  auto o = MetricsData::to_json();
  o["is_complete"] = is_complete;
  o["probability"] = probability;
  o["e2e_processing_time_ms"] = e2e_processing_time_ms;
  return o;
}

}  // namespace pipecat
