#include "pipecat/observers/service_metrics_observer.hpp"

#include <chrono>

#include "pipecat/metrics/metrics.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

double system_seconds() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

const char* to_string(ServiceLatencyKind kind) {
  switch (kind) {
    case ServiceLatencyKind::TTFB: return "ttfb";
    case ServiceLatencyKind::TTFA: return "ttfa";
    case ServiceLatencyKind::TTFAT: return "ttfat";
  }
  return "";
}

const char* to_string(ServiceUsageKind kind) {
  switch (kind) {
    case ServiceUsageKind::STT: return "stt";
    case ServiceUsageKind::LLM: return "llm";
    case ServiceUsageKind::TTS: return "tts";
  }
  return "";
}

ServiceMetricsObserver::ServiceMetricsObserver(std::function<double()> time_source)
    : BaseObserver(default_object_name("ServiceMetricsObserver"), false),
      now_(time_source ? std::move(time_source) : system_seconds) {
  register_event_handler("on_service_latency");
  register_event_handler("on_service_usage");
}

Awaitable<void> ServiceMetricsObserver::on_push_frame(const FramePushed& data) {
  // Metrics travel in one direction: a frame broadcast both ways would arrive as two and be reported twice.
  auto* frame = frame_cast<MetricsFrame>(data.frame);
  if (!frame) co_return;

  for (auto& metrics : frame->data) {
    auto latency = [&](ServiceLatencyKind kind, double seconds) {
      ServiceLatencyRecord r;
      r.kind = kind;
      r.processor = metrics->processor;
      r.model = metrics->model;
      r.timestamp = now_();
      r.seconds = seconds;
      return r;
    };
    auto usage = [&](ServiceUsageKind kind) {
      ServiceUsageRecord r;
      r.kind = kind;
      r.processor = metrics->processor;
      r.model = metrics->model;
      r.timestamp = now_();
      return r;
    };

    if (auto* m = dynamic_cast<TTFAMetricsData*>(metrics.get())) {
      auto r = latency(ServiceLatencyKind::TTFA, m->ttfa);
      r.ttfb_secs = m->ttfb;
      r.leading_silence_secs = m->leading_silence;
      co_await call_event_handler("on_service_latency", std::move(r));
    } else if (auto* m = dynamic_cast<TTFATMetricsData*>(metrics.get())) {
      auto r = latency(ServiceLatencyKind::TTFAT, m->ttfat);
      r.ttfb_secs = m->ttfb;
      r.thinking_time_secs = m->thinking_time;
      co_await call_event_handler("on_service_latency", std::move(r));
    } else if (auto* m = dynamic_cast<TTFBMetricsData*>(metrics.get())) {
      co_await call_event_handler("on_service_latency", latency(ServiceLatencyKind::TTFB, m->value));
    } else if (auto* m = dynamic_cast<LLMUsageMetricsData*>(metrics.get())) {
      auto r = usage(ServiceUsageKind::LLM);
      r.prompt_tokens = m->value.prompt_tokens;
      r.completion_tokens = m->value.completion_tokens;
      r.total_tokens = m->value.total_tokens;
      r.cache_read_input_tokens = m->value.cache_read_input_tokens;
      r.cache_creation_input_tokens = m->value.cache_creation_input_tokens;
      r.reasoning_tokens = m->value.reasoning_tokens;
      r.input_audio_tokens = m->value.input_audio_tokens;
      r.output_audio_tokens = m->value.output_audio_tokens;
      r.cache_read_input_audio_tokens = m->value.cache_read_input_audio_tokens;
      co_await call_event_handler("on_service_usage", std::move(r));
    } else if (auto* m = dynamic_cast<STTUsageMetricsData*>(metrics.get())) {
      auto r = usage(ServiceUsageKind::STT);
      r.audio_seconds = m->value.audio_seconds;
      co_await call_event_handler("on_service_usage", std::move(r));
    } else if (auto* m = dynamic_cast<TTSUsageMetricsData*>(metrics.get())) {
      auto r = usage(ServiceUsageKind::TTS);
      r.characters = m->value;
      co_await call_event_handler("on_service_usage", std::move(r));
    }
  }
}

}  // namespace pipecat
