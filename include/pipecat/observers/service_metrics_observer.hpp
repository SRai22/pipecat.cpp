// Observer reporting what each service spent and consumed.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Which measurement of a service's own time a record carries.
enum class ServiceLatencyKind { TTFB, TTFA, TTFAT };

/// "ttfb", "ttfa" or "ttfat".
const char* to_string(ServiceLatencyKind kind);

/// Which kind of service consumed something.
enum class ServiceUsageKind { STT, LLM, TTS };

/// "stt", "llm" or "tts".
const char* to_string(ServiceUsageKind kind);

/// One measurement of how long a service took.
struct ServiceLatencyRecord {
  ServiceLatencyKind kind = ServiceLatencyKind::TTFB;
  /// Name of the processor that reported it.
  std::string processor;
  /// Model the processor was using, where it names one.
  std::optional<std::string> model;
  /// Unix timestamp when the measurement was observed, in seconds.
  double timestamp = 0;
  /// The measurement itself, in seconds.
  double seconds = 0;
  /// The time to first byte the measurement builds on, for the kinds that report one.
  std::optional<double> ttfb_secs;
  /// Silence at the head of the first audio, for time to first audio.
  std::optional<double> leading_silence_secs;
  /// Time between a model's first output and its first answer token, for time to first answer token.
  std::optional<double> thinking_time_secs;
};

/// What one service consumed doing a piece of work. A field is set only where the kind of service reports it.
struct ServiceUsageRecord {
  ServiceUsageKind kind = ServiceUsageKind::LLM;
  std::string processor;
  std::optional<std::string> model;
  double timestamp = 0;

  std::optional<double> audio_seconds;  ///< Audio transcribed, for speech-to-text.
  std::optional<int64_t> characters;    ///< Characters synthesised, for text-to-speech.

  std::optional<int64_t> prompt_tokens;  ///< The rest are for an LLM.
  std::optional<int64_t> completion_tokens;
  std::optional<int64_t> total_tokens;
  std::optional<int64_t> cache_read_input_tokens;
  std::optional<int64_t> cache_creation_input_tokens;
  std::optional<int64_t> reasoning_tokens;
  std::optional<int64_t> input_audio_tokens;
  std::optional<int64_t> output_audio_tokens;
  std::optional<int64_t> cache_read_input_audio_tokens;
};

/// Reports each metric a service publishes as its own record, one per piece of work (a turn with two
/// inferences reports two) so a consumer groups them by turn, session or model as it needs. What a service
/// made someone wait for is here; processing time, text aggregation and smart-turn predictions are not.
///
/// Events: on_service_latency(ServiceLatencyRecord), on_service_usage(ServiceUsageRecord)
class ServiceMetricsObserver : public BaseObserver {
 public:
  /// `time_source` reads the current time in seconds; a test can supply one to place records.
  explicit ServiceMetricsObserver(std::function<double()> time_source = {});

  Awaitable<void> on_push_frame(const FramePushed& data) override;

 private:
  std::function<double()> now_;
};

}  // namespace pipecat
