#include "pipecat/observers/user_bot_latency_observer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "pipecat/metrics/metrics.hpp"
#include "pipecat/processors/frame_processor.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

using Kind = UserBotLatencyObserver::MomentKind;

double system_seconds() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/// Which end of a span supplies its owner, when a fixed one does not.
enum class OwnerFrom { Literal, Opener, Closer };

/// One stretch of a cycle, named by the moments at its ends.
struct Span {
  Kind start;
  Kind end;
  const char* key;
  const char* label;
  /// The setting that governs the time or the bot whose code spends it; unused unless `from` is Literal.
  const char* owner;
  OwnerFrom from;
  /// A core stage stays listed however brief, so the timeline keeps its shape from one turn to the next.
  bool core;
};

constexpr const char* TURN_COMPLETION = "config: filter_incomplete_user_turns";

// Each pair of adjacent moments names the span between them; a pair that is absent leaves that stretch unnamed,
// to be reported as pipeline time.
const std::vector<Span>& spans_table() {
  static const std::vector<Span> spans = {
      // Silence the VAD had to hear before it would call the turn over: a setting, not a service.
      {Kind::Silence, Kind::VadStop, "endpointing_wait", "endpointing wait", "config: VAD stop_secs",
       OwnerFrom::Literal, true},
      // From a pipeline ready with a client on it to the bot asking for something to say.
      {Kind::Ready, Kind::LlmRequest, "first_request", "first request", "bot", OwnerFrom::Literal, true},
      {Kind::VadStop, Kind::Transcript, "transcription", "transcription", "", OwnerFrom::Closer, true},
      // Whatever decides the user is done: a speech timeout, a smart-turn model, or an external signal.
      {Kind::Transcript, Kind::LlmRequest, "turn_detection", "turn detection", "config: user turn strategies",
       OwnerFrom::Literal, true},
      {Kind::LlmRequest, Kind::LlmChunk, "llm_inference", "LLM inference", "", OwnerFrom::Opener, true},
      // The gate reading the verdict, whichever way it went.
      {Kind::LlmChunk, Kind::MarkerComplete, "turn_completion", "turn completion", TURN_COMPLETION,
       OwnerFrom::Literal, false},
      {Kind::LlmChunk, Kind::MarkerIncomplete, "turn_completion", "turn completion", TURN_COMPLETION,
       OwnerFrom::Literal, false},
      // The token the marker occupies before anything can be spoken.
      {Kind::MarkerComplete, Kind::FirstText, "turn_completion", "turn completion", TURN_COMPLETION,
       OwnerFrom::Literal, false},
      {Kind::MarkerIncomplete, Kind::LlmRequest, "waiting_for_user", "waiting for user", TURN_COMPLETION,
       OwnerFrom::Literal, false},
      // Between the first chunk and the call being dispatched the LLM is still writing the call.
      {Kind::LlmChunk, Kind::HandlersStart, "llm_tool_call", "LLM tool call", "", OwnerFrom::Opener, false},
      {Kind::HandlersStart, Kind::HandlersEnd, "function_handler", "function handler", "", OwnerFrom::Closer, false},
      // Waiting for a full sentence before speaking any of it.
      {Kind::FirstText, Kind::Sentence, "sentence_aggregation", "sentence aggregation",
       "config: text_aggregation_mode", OwnerFrom::Literal, false},
      {Kind::Sentence, Kind::FirstAudio, "speech_synthesis", "speech synthesis", "", OwnerFrom::Closer, true},
      {Kind::FirstText, Kind::FirstAudio, "speech_synthesis", "speech synthesis", "", OwnerFrom::Closer, true},
      {Kind::FirstAudio, Kind::BotSpeaking, "output_transport", "output transport", "", OwnerFrom::Closer, false},
  };
  return spans;
}

// One stretch is two spans rather than one, so it is chosen rather than looked up: where turn completion is in
// use, a response that carried no marker is buffered whole before anything can be spoken; where it is not, the
// same wait is the LLM still streaming, so its inference covers it.
const Span AWAITING_SPEAKABLE_TEXT = {Kind::LlmChunk, Kind::FirstText, "awaiting_speakable_text",
                                      "awaiting speakable text", "", OwnerFrom::Closer, false};
const Span LLM_INFERENCE_UNTIL_TEXT = {Kind::LlmChunk, Kind::FirstText, "llm_inference", "LLM inference", "",
                                       OwnerFrom::Opener, true};

std::string format(const char* fmt, double v, const std::string& a = {}, const std::string& b = {}) {
  char buf[512];
  std::snprintf(buf, sizeof buf, fmt, v, a.c_str(), b.c_str());
  return buf;
}

}  // namespace

const char* to_string(LatencyOwnerKind kind) {
  switch (kind) {
    case LatencyOwnerKind::Service: return "service";
    case LatencyOwnerKind::Setting: return "setting";
    case LatencyOwnerKind::Bot: return "bot";
    case LatencyOwnerKind::Pipeline: return "pipeline";
  }
  return "";
}

const char* to_string(MeasuredFrom from) {
  return from == MeasuredFrom::ClientConnected ? "client_connected" : "user_silence";
}

std::vector<std::string> LatencyBreakdown::turn_contribution_lines(bool by_cost) const {
  if (contributions.empty()) return {};
  auto ordered = contributions;
  if (by_cost)
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](auto& a, auto& b) { return a.duration_secs > b.duration_secs; });
  std::vector<std::string> lines;
  double total = 0;
  for (auto& c : ordered) {
    char buf[512];
    std::snprintf(buf, sizeof buf, "%6.3fs  %-20s [%s]", c.duration_secs, c.label.c_str(), c.owner.c_str());
    lines.push_back(buf);
  }
  for (auto& c : contributions) total += c.duration_secs;
  lines.push_back(format("%6.3fs  TOTAL%s", total,
                         measured_from == MeasuredFrom::ClientConnected ? " (from client connected)" : ""));
  return lines;
}

UserBotLatencyObserver::UserBotLatencyObserver(double min_contribution_secs, std::function<double()> time_source)
    : BaseObserver(default_object_name("UserBotLatencyObserver"), false),
      min_contribution_secs_(min_contribution_secs),
      now_(time_source ? std::move(time_source) : system_seconds) {
  register_event_handler("on_latency_measured");
  register_event_handler("on_latency_breakdown");
  register_event_handler("on_first_bot_speech_latency");
}

Awaitable<void> UserBotLatencyObserver::on_pipeline_started() {
  if (!pipeline_started_time_) pipeline_started_time_ = now_();
  co_return;
}

Awaitable<void> UserBotLatencyObserver::on_push_frame(const FramePushed& data) {
  if (data.direction != FrameDirection::Downstream) co_return;
  auto& frame = data.frame;
  std::string source = data.source ? data.source->name() : std::string();

  if (is<ClientConnectedFrame>(frame)) {
    if (!client_connected_time_) client_connected_time_ = now_();
    co_return;
  }

  if (is<VADUserStartedSpeakingFrame>(frame)) {
    user_stopped_time_.reset();
    reset_accumulators();
    // A user who speaks before the bot's first speech ends the greeting measurement, which only means
    // something for a greeting.
    first_bot_speech_measured_ = true;
  } else if (auto* vad = frame_cast<VADUserStoppedSpeakingFrame>(frame)) {
    // The user fell silent when the VAD decided minus the silence it had to hear first.
    user_stopped_time_ = vad->timestamp - vad->stop_secs;
    user_turn_start_time_ = user_stopped_time_;
    mark(MomentKind::VadStop, vad->timestamp);
  } else if (is<UserStoppedSpeakingFrame>(frame)) {
    if (user_stopped_time_) user_turn_ = now_() - *user_stopped_time_;
  } else if (is<TranscriptionFrame>(frame)) {
    // A service can finalise an utterance in several pieces; the turn is not detectable until the last, so a
    // later one replaces the earlier until the LLM is asked.
    if (!seen(MomentKind::LlmRequest)) {
      std::erase_if(moments_, [](auto& m) { return m.kind == MomentKind::Transcript; });
      mark(MomentKind::Transcript, std::nullopt, source);
    }
  } else if (is<LLMFullResponseStartFrame>(frame)) {
    llm_request_ = mark(MomentKind::LlmRequest, std::nullopt, source);
  } else if (auto* marker = frame_cast<LLMMarkerFrame>(frame)) {
    // A stand-alone marker holds the turn open; one that prefixes a response is the completion the pipeline was
    // waiting for. A turn can be held more than once, so every incomplete verdict is recorded.
    markers_seen_ = true;
    bool incomplete = marker->append_to_context_immediately;
    mark(incomplete ? MomentKind::MarkerIncomplete : MomentKind::MarkerComplete, std::nullopt, {}, !incomplete);
  } else if (is<LLMTextFrame>(frame)) {
    mark(MomentKind::FirstText, std::nullopt, source, true);
  } else if (is<TTSAudioRawFrame>(frame)) {
    mark(MomentKind::FirstAudio, std::nullopt, source, true);
  } else if (is<InterruptionFrame>(frame)) {
    // Stale metrics from cancelled LLM and TTS cycles.
    reset_accumulators();
  } else if (auto* call = frame_cast<FunctionCallInProgressFrame>(frame)) {
    function_call_starts_[call->tool_call_id] = {call->function_name, now_()};
  } else if (auto* result = frame_cast<FunctionCallResultFrame>(frame)) {
    if (auto it = function_call_starts_.find(result->tool_call_id); it != function_call_starts_.end()) {
      function_call_metrics_.push_back({it->second.first, it->second.second, now_() - it->second.second});
      function_call_starts_.erase(it);
    }
  } else if (auto* metrics = frame_cast<MetricsFrame>(frame)) {
    handle_metrics_frame(*metrics);
  } else if (is<BotStartedSpeakingFrame>(frame)) {
    mark(MomentKind::BotSpeaking, std::nullopt, source, true);
    co_await handle_bot_started_speaking();
  }
}

std::optional<UserBotLatencyObserver::Moment> UserBotLatencyObserver::mark(MomentKind kind, std::optional<double> at,
                                                                         std::string source, bool once,
                                                                         bool derived) {
  if (!measuring()) return std::nullopt;
  if (once && seen(kind)) return std::nullopt;
  Moment m{at ? *at : now_(), kind, std::move(source), derived};
  moments_.push_back(m);
  return m;
}

bool UserBotLatencyObserver::seen(MomentKind kind) const {
  return std::any_of(moments_.begin(), moments_.end(), [&](auto& m) { return m.kind == kind; });
}

bool UserBotLatencyObserver::measuring() const {
  // A cycle is open during a user turn, or while waiting for the greeting.
  return user_stopped_time_ || (client_connected_time_ && !first_bot_speech_measured_);
}

std::vector<UserBotLatencyObserver::Moment> UserBotLatencyObserver::derived_moments() const {
  std::vector<Moment> moments;
  auto first_text = std::find_if(moments_.begin(), moments_.end(), [](auto& m) { return m.kind == MomentKind::FirstText; });
  if (first_text != moments_.end() && text_aggregation_ && text_aggregation_->duration_secs > 0)
    moments.push_back({first_text->at + text_aggregation_->duration_secs, MomentKind::Sentence, {}, true});

  // Handlers dispatched together run concurrently, so they become one pair of moments named for the one the
  // wait depends on: listing each would count the same stretch of wall clock more than once.
  for (auto& group : concurrent_handlers()) {
    auto slowest = *std::max_element(group.begin(), group.end(),
                                     [](auto& a, auto& b) { return a.duration_secs < b.duration_secs; });
    // max_element returns the first of equals, as Python's max does.
    std::string owner = slowest.function_name;
    if (group.size() > 1) owner += " +" + std::to_string(group.size() - 1);
    double start = group.front().start_time, end = 0;
    for (auto& c : group) {
      start = std::min(start, c.start_time);
      end = std::max(end, c.start_time + c.duration_secs);
    }
    moments.push_back({start, MomentKind::HandlersStart, {}, true});
    moments.push_back({end, MomentKind::HandlersEnd, owner, true});
  }
  return moments;
}

std::vector<std::vector<FunctionCallMetrics>> UserBotLatencyObserver::concurrent_handlers() const {
  std::vector<std::vector<FunctionCallMetrics>> groups;
  auto calls = function_call_metrics_;
  std::stable_sort(calls.begin(), calls.end(), [](auto& a, auto& b) { return a.start_time < b.start_time; });
  for (auto& call : calls) {
    double group_end = 0;
    if (!groups.empty())
      for (auto& c : groups.back()) group_end = std::max(group_end, c.start_time + c.duration_secs);
    if (!groups.empty() && call.start_time <= group_end)
      groups.back().push_back(call);
    else
      groups.push_back({call});
  }
  return groups;
}

std::vector<LatencyContribution> UserBotLatencyObserver::build_contributions() const {
  std::optional<double> start = user_turn_start_time_;
  if (!start) {
    // A greeting begins once the pipeline is ready and someone is there to hear it, whichever came second:
    // before the pipeline started the startup report has the time; before a client connected the bot was
    // waiting on a person rather than working.
    for (auto t : {client_connected_time_, pipeline_started_time_})
      if (t) start = start ? std::max(*start, *t) : *t;
  }
  if (!start || !seen(MomentKind::BotSpeaking)) return {};

  std::vector<Moment> moments;
  moments.push_back({*start, user_turn_start_time_ ? MomentKind::Silence : MomentKind::Ready, {}, false});
  for (auto& m : moments_)
    if (m.at >= *start) moments.push_back(m);
  for (auto& m : derived_moments()) moments.push_back(m);
  // A derived moment sits at or before the frame that reported it, so it goes first when they share a time.
  std::stable_sort(moments.begin(), moments.end(), [](auto& a, auto& b) {
    return a.at != b.at ? a.at < b.at : (a.derived && !b.derived);
  });

  std::vector<LatencyContribution> spans;
  std::vector<std::string> core;
  for (size_t i = 0; i + 1 < moments.size(); ++i) {
    auto &opener = moments[i], &closer = moments[i + 1];
    if (closer.at <= opener.at) continue;
    const Span* span = nullptr;
    if (opener.kind == MomentKind::LlmChunk && closer.kind == MomentKind::FirstText) {
      span = markers_seen_ ? &AWAITING_SPEAKABLE_TEXT : &LLM_INFERENCE_UNTIL_TEXT;
    } else {
      for (auto& s : spans_table())
        if (s.start == opener.kind && s.end == closer.kind) span = &s;
    }
    if (!span) continue;
    std::string owner;
    auto owner_kind = LatencyOwnerKind::Service;
    if (span->from == OwnerFrom::Opener) {
      owner = opener.source;
    } else if (span->from == OwnerFrom::Closer) {
      owner = closer.source;
    } else {
      // A literal owner is not a processor: either the setting that governs the time, or the bot's own code.
      owner = span->owner;
      owner_kind = owner.rfind("config: ", 0) == 0 ? LatencyOwnerKind::Setting : LatencyOwnerKind::Bot;
    }
    if (span->core) core.push_back(span->label);
    spans.push_back({span->key, span->label, owner, owner_kind, opener.at, closer.at - opener.at});
  }

  // A marker sits in the middle of what a reader thinks of as one stretch, so the table names both halves the
  // same way and they are joined here. Only spans that meet are joined: two of the same name either side of an
  // unnamed gap stay apart, so the gap is reported rather than absorbed.
  std::vector<LatencyContribution> merged;
  for (auto& span : spans) {
    if (!merged.empty()) {
      auto& prev = merged.back();
      bool touching = span.start_time - (prev.start_time + prev.duration_secs) < PRINTS_AS_ZERO_SECS;
      if (touching && prev.label == span.label && prev.owner == span.owner) {
        prev.duration_secs = (span.start_time + span.duration_secs) - prev.start_time;
        continue;
      }
    }
    merged.push_back(span);
  }

  // A core stage stays listed however brief, but nothing is listed that would print as zero.
  std::vector<LatencyContribution> named;
  double named_secs = 0;
  for (auto& c : merged) {
    bool is_core = std::find(core.begin(), core.end(), c.label) != core.end();
    if (c.duration_secs >= min_contribution_secs_ || (is_core && c.duration_secs >= PRINTS_AS_ZERO_SECS)) {
      named_secs += c.duration_secs;
      named.push_back(c);
    }
  }

  // Time the named stages did not cover, including what the threshold filtered out. It is spread across the
  // cycle rather than sitting anywhere in it, so it is listed last, whenever there is any, so the contributions
  // always sum to the interval they describe.
  double pipeline_secs = (moments.back().at - *start) - named_secs;
  if (pipeline_secs >= PRINTS_AS_ZERO_SECS)
    named.push_back({"pipeline", "pipeline", "pipecat", LatencyOwnerKind::Pipeline, *start, pipeline_secs});
  return named;
}

Awaitable<void> UserBotLatencyObserver::handle_bot_started_speaking() {
  bool emit_breakdown = false;

  // One-time first bot speech measurement: client connected to first speech.
  if (client_connected_time_ && !first_bot_speech_measured_) {
    first_bot_speech_measured_ = true;
    co_await call_event_handler("on_first_bot_speech_latency", now_() - *client_connected_time_);
    emit_breakdown = true;
  }

  if (user_stopped_time_) {
    double latency = now_() - *user_stopped_time_;
    user_stopped_time_.reset();
    co_await call_event_handler("on_latency_measured", latency);
    emit_breakdown = true;
  }

  if (emit_breakdown) {
    LatencyBreakdown breakdown;
    breakdown.contributions = build_contributions();
    breakdown.ttfb = ttfb_;
    if (!breakdown.contributions.empty())
      breakdown.measured_from = user_turn_start_time_ ? MeasuredFrom::UserSilence : MeasuredFrom::ClientConnected;
    for (auto& c : breakdown.contributions) breakdown.total_secs += c.duration_secs;
    breakdown.text_aggregation = text_aggregation_;
    breakdown.user_turn_start_time = user_turn_start_time_;
    breakdown.user_turn_secs = user_turn_;
    breakdown.function_calls = function_call_metrics_;
    co_await call_event_handler("on_latency_breakdown", std::move(breakdown));
    reset_accumulators();
  }
}

void UserBotLatencyObserver::handle_metrics_frame(const MetricsFrame& frame) {
  bool waiting_for_first_speech = client_connected_time_ && !first_bot_speech_measured_;
  if (!user_stopped_time_ && !waiting_for_first_speech) return;

  double now = now_();
  for (auto& data : frame.data) {
    if (auto* ttfb = dynamic_cast<TTFBMetricsData*>(data.get()); ttfb && ttfb->value > 0) {
      ttfb_.push_back({ttfb->processor, ttfb->model, now - ttfb->value, ttfb->value});
      if (llm_request_ && ttfb->processor == llm_request_->source) {
        // The first chunk landed before this metric was pushed, so cap it there rather than letting a derived
        // moment sort after the frames that followed it.
        mark(MomentKind::LlmChunk, std::min(llm_request_->at + ttfb->value, now), llm_request_->source, false, true);
      }
    } else if (auto* agg = dynamic_cast<TextAggregationMetricsData*>(data.get())) {
      // Only the first measurement counts: it is the one that affects the initial speaking latency.
      if (!text_aggregation_) text_aggregation_ = TextAggregationBreakdownMetrics{agg->processor, now - agg->value, agg->value};
    }
  }
}

void UserBotLatencyObserver::reset_accumulators() {
  moments_.clear();
  llm_request_.reset();
  ttfb_.clear();
  text_aggregation_.reset();
  user_turn_start_time_.reset();
  user_turn_.reset();
  function_call_starts_.clear();
  function_call_metrics_.clear();
}

}  // namespace pipecat
