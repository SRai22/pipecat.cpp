// Observer measuring how long the bot takes to answer, and where the time went.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Contributions shorter than this are frame hops rather than work worth naming, so they are rolled into the
/// single pipeline contribution.
inline constexpr double MIN_CONTRIBUTION_SECS = 0.005;

/// Half of the last digit `turn_contribution_lines` prints, below which a span would show as zero and so is not
/// part of the timeline at all.
inline constexpr double PRINTS_AS_ZERO_SECS = 0.0005;

/// Where a measured interval was anchored: a greeting is timed from the client connecting, a turn from the user
/// falling silent, so a partial interval is never mistaken for a whole one.
enum class MeasuredFrom { UserSilence, ClientConnected };

/// What kind of thing a contribution's owner is: a service that could be swapped, a setting the bot chose, the
/// bot's own code, or the pipeline between them.
enum class LatencyOwnerKind { Service, Setting, Bot, Pipeline };

/// "service", "setting", "bot" or "pipeline".
const char* to_string(LatencyOwnerKind kind);
/// "user_silence" or "client_connected".
const char* to_string(MeasuredFrom from);

/// A time to first byte with its start, for placing it on a timeline.
struct TTFBBreakdownMetrics {
  std::string processor;
  std::optional<std::string> model;
  double start_time = 0;
  double duration_secs = 0;
};

/// A text aggregation measurement with its start.
struct TextAggregationBreakdownMetrics {
  std::string processor;
  double start_time = 0;
  double duration_secs = 0;
};

/// Latency of one function call execution.
struct FunctionCallMetrics {
  std::string function_name;
  double start_time = 0;
  double duration_secs = 0;
};

/// One named part of the user-to-bot interval. Contributions account for the whole interval, so their durations
/// sum to the measured latency. Unlike a TTFB, they also name time no service measures: the silence a VAD waits
/// out, the tokens a turn-completion marker occupies, or a hold while the pipeline waits for the user.
struct LatencyContribution {
  /// Stable identifier, safe to group on; unlike `label` it survives being reworded.
  std::string key;
  /// What the time was spent on.
  std::string label;
  /// What spent it: a processor name, or a `config:` tag naming the setting that governs it.
  std::string owner;
  LatencyOwnerKind owner_kind = LatencyOwnerKind::Service;
  double start_time = 0;
  double duration_secs = 0;
};

/// Latency breakdown of one user-to-bot cycle, collected between the user's VAD stop and the bot's first speech
/// when metrics are enabled.
struct LatencyBreakdown {
  std::vector<TTFBBreakdownMetrics> ttfb;
  /// Named parts in chronological order, summing to `total_secs`. A part is listed only if it happened.
  std::vector<LatencyContribution> contributions;
  std::optional<MeasuredFrom> measured_from;
  double total_secs = 0;
  /// First text aggregation measurement: the cost of sentence aggregation in the TTS pipeline.
  std::optional<TextAggregationBreakdownMetrics> text_aggregation;
  /// When the user actually stopped speaking (the VAD's decision time minus its stop silence).
  std::optional<double> user_turn_start_time;
  /// From the user actually stopping to the turn being released, including VAD silence, transcription finalisation
  /// and any turn analyzer wait.
  std::optional<double> user_turn_secs;
  std::vector<FunctionCallMetrics> function_calls;

  /// One line per contribution, then a total line; empty with no contributions. `by_cost` orders by duration,
  /// largest first, rather than in the order things happened.
  std::vector<std::string> turn_contribution_lines(bool by_cost = false) const;
};

/// Measures the time between the user stopping speaking (`VADUserStoppedSpeakingFrame`) and the bot starting to
/// speak (`BotStartedSpeakingFrame`). With metrics enabled it also breaks the interval into named contributions.
///
/// Events:
/// - on_latency_measured(double seconds): user stopped speaking to bot started speaking.
/// - on_latency_breakdown(LatencyBreakdown): at each bot start, with what was collected in the cycle.
/// - on_first_bot_speech_latency(double seconds): once, from the client connecting to the bot's first speech.
class UserBotLatencyObserver : public BaseObserver {
 public:
  /// `min_contribution_secs`: shorter contributions are rolled into the pipeline entry; 0 lists every one.
  /// `time_source` reads the current time in seconds; a test can supply one to drive a cycle without waiting.
  explicit UserBotLatencyObserver(double min_contribution_secs = MIN_CONTRIBUTION_SECS,
                                  std::function<double()> time_source = {});

  /// A greeting is timed from here, where StartupTimingObserver stops measuring, so the two reports meet.
  Awaitable<void> on_pipeline_started() override;
  Awaitable<void> on_push_frame(const FramePushed& data) override;

  /// The points in a cycle a contribution starts or ends at. Most are frames; `LlmChunk` and `Sentence` are
  /// worked back from a service's own metric, because no frame marks them.
  enum class MomentKind {
    Silence,
    Ready,
    VadStop,
    Transcript,
    LlmRequest,
    LlmChunk,
    MarkerComplete,
    MarkerIncomplete,
    HandlersStart,
    HandlersEnd,
    FirstText,
    Sentence,
    FirstAudio,
    BotSpeaking
  };

 private:
  struct Moment {
    double at = 0;
    MomentKind kind = MomentKind::Silence;
    std::string source;
    /// Worked back from a metric rather than observed; it sorts before an observed one at the same time.
    bool derived = false;
  };

  std::optional<Moment> mark(MomentKind kind, std::optional<double> at = std::nullopt, std::string source = {},
                             bool once = false, bool derived = false);
  bool seen(MomentKind kind) const;
  bool measuring() const;
  std::vector<Moment> derived_moments() const;
  std::vector<std::vector<FunctionCallMetrics>> concurrent_handlers() const;
  std::vector<LatencyContribution> build_contributions() const;
  Awaitable<void> handle_bot_started_speaking();
  void handle_metrics_frame(const MetricsFrame& frame);
  void reset_accumulators();

  double min_contribution_secs_;
  std::function<double()> now_;
  std::optional<double> user_stopped_time_;
  std::optional<double> user_turn_start_time_;
  std::optional<double> user_turn_;
  std::optional<double> client_connected_time_;
  std::optional<double> pipeline_started_time_;
  bool first_bot_speech_measured_ = false;

  std::vector<Moment> moments_;
  std::optional<Moment> llm_request_;
  /// Whether this bot uses turn completion at all, which a marker frame proves. Kept across cycles.
  bool markers_seen_ = false;

  std::vector<TTFBBreakdownMetrics> ttfb_;
  std::optional<TextAggregationBreakdownMetrics> text_aggregation_;
  std::map<std::string, std::pair<std::string, double>> function_call_starts_;
  std::vector<FunctionCallMetrics> function_call_metrics_;
};

}  // namespace pipecat
