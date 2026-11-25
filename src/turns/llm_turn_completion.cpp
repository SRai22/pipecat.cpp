#include "pipecat/turns/llm_turn_completion.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

//
// LLMTurnCompletionExtension
//

LLMTurnCompletionExtension::LLMTurnCompletionExtension(UserTurnCompletionConfig config) : config_(std::move(config)) {
  // Closer to the service than any other reader of the model's output: the marker opens the response,
  // and what follows it reads differently once it is stripped.
  order_ = -1;
}

Awaitable<void> LLMTurnCompletionExtension::process_frame(FramePtr frame, FrameDirection) {
  if (is<InterruptionFrame>(frame)) {
    for (auto& text : reset_turn()) co_await push_frame(text);
  } else if (auto* context = frame_cast<LLMContextFrame>(frame)) {
    context_frame_id_ = context->id;
    turn_completion_reported_ = false;
  }
}

Awaitable<std::vector<FramePtr>> LLMTurnCompletionExtension::filter_push_frame(FramePtr frame, FrameDirection) {
  if (is<FunctionCallsStartedFrame>(frame)) {
    // A tool call is the LLM judging the turn complete. Reported before the function dispatches, so the
    // turn can end before its result reaches the assistant aggregator.
    co_await report_turn_completion("complete", std::nullopt);
  } else if (is<LLMFullResponseStartFrame>(frame)) {
    response_raw_.clear();
    response_marker_.reset();
  } else if (is<LLMFullResponseEndFrame>(frame)) {
    // A response that ends without a marker or a tool call carries no judgment.
    co_await report_turn_completion(std::nullopt, std::nullopt);
    std::vector<FramePtr> frames;
    if (auto report = response_report()) frames.push_back(std::move(report));
    for (auto& f : reset_turn()) frames.push_back(std::move(f));
    frames.push_back(frame);
    co_return frames;
  } else if (auto* text = frame_cast<LLMTextFrame>(frame)) {
    co_return co_await filter_text(frame);
  }
  co_return std::vector<FramePtr>{frame};
}

Awaitable<std::vector<FramePtr>> LLMTurnCompletionExtension::filter_text(FramePtr frame_ptr) {
  const auto& frame = *frame_cast<LLMTextFrame>(frame_ptr);
  response_raw_ += frame.text;
  // The prompt tells the LLM to emit only the marker; if it streams more text, keep suppressing it.
  if (verdict_ == Verdict::Incomplete) co_return std::vector<FramePtr>{};
  if (verdict_ == Verdict::Complete) co_return std::vector<FramePtr>{frame_ptr};

  turn_text_buffer_ += frame.text;
  // Short or long: the user was cut off or needs time, and the marker is the whole response.
  const std::string* incomplete = nullptr;
  const char* kind = nullptr;
  if (turn_text_buffer_.find(config_.incomplete_short_marker) != std::string::npos) {
    incomplete = &config_.incomplete_short_marker;
    kind = "short";
  } else if (turn_text_buffer_.find(config_.incomplete_long_marker) != std::string::npos) {
    incomplete = &config_.incomplete_long_marker;
    kind = "long";
  }
  if (incomplete) {
    logger::debug("INCOMPLETE {} detected, suppressing text", kind);
    verdict_ = Verdict::Incomplete;
    turn_text_buffer_.clear();
    // The bot speaks nothing for an incomplete turn, so the marker is the whole context entry.
    std::vector<FramePtr> frames;
    frames.push_back(co_await mark(*incomplete, kind));
    co_return frames;
  }

  if (auto at = turn_text_buffer_.find(config_.complete_marker); at != std::string::npos) {
    logger::debug("COMPLETE detected, pushing buffered text");
    // The assistant aggregator prepends the marker to the text that follows, so the context message
    // reads "<marker> <response>".
    // The marker and text can arrive in one chunk, so split the buffer at the marker. Taken before the
    // await below, which an interruption can overtake.
    std::string remaining = turn_text_buffer_.substr(at + config_.complete_marker.size());
    if (remaining.starts_with(' ')) remaining.erase(0, 1);
    turn_text_buffer_.clear();
    verdict_ = Verdict::Complete;
    std::vector<FramePtr> frames;
    frames.push_back(co_await mark(config_.complete_marker, "complete"));
    if (!remaining.empty()) frames.push_back(std::make_shared<LLMTextFrame>(remaining));
    co_return frames;
  }
  co_return std::vector<FramePtr>{};
}

Awaitable<FramePtr> LLMTurnCompletionExtension::mark(const std::string& marker, const std::string& kind) {
  response_marker_ = std::make_pair(marker, kind);
  co_await report_turn_completion(kind, marker);
  auto frame = std::make_shared<LLMMarkerFrame>(marker);
  // Only a complete turn's marker belongs to the response that follows.
  frame->append_to_context_immediately = kind != "complete";
  co_return frame;
}

Awaitable<void> LLMTurnCompletionExtension::report_turn_completion(std::optional<std::string> kind,
                                                                   std::optional<std::string> marker) {
  if (turn_completion_reported_) co_return;
  turn_completion_reported_ = true;
  auto report = std::make_shared<UserTurnCompletionFrame>();
  report->kind = kind;
  report->marker = std::move(marker);
  report->context_frame_id = context_frame_id_;
  co_await push_frame(report, FrameDirection::Upstream);
  if (kind == "complete") co_await broadcast_frame<UserTurnInferenceCompletedFrame>();
}

FramePtr LLMTurnCompletionExtension::response_report() {
  if (response_raw_.empty() && !response_marker_) return nullptr;
  auto report = std::make_shared<LLMMarkerResponseFrame>();
  report->raw = std::move(response_raw_);
  if (response_marker_) {
    report->marker = response_marker_->first;
    report->kind = response_marker_->second;
  }
  auto markers = config_.markers();
  report->markers.assign(markers.begin(), markers.end());
  response_raw_.clear();
  response_marker_.reset();
  return report;
}

std::vector<FramePtr> LLMTurnCompletionExtension::reset_turn() {
  std::vector<FramePtr> frames;
  if (verdict_ == Verdict::None && !turn_text_buffer_.empty()) {
    logger::warning(
        "the LLM response did not contain a turn completion marker ({}/{}/{}). Pushing its text anyway. "
        "The system prompt may be missing the turn completion instructions.",
        config_.complete_marker, config_.incomplete_short_marker, config_.incomplete_long_marker);
    frames.push_back(std::make_shared<LLMTextFrame>(turn_text_buffer_));
  }
  turn_text_buffer_.clear();
  verdict_ = Verdict::None;
  return frames;
}

//
// LLMTurnCompletionUserTurnStopStrategy
//

LLMTurnCompletionUserTurnStopStrategy::LLMTurnCompletionUserTurnStopStrategy(UserTurnCompletionConfig config)
    : BaseUserTurnStopStrategy("LLMTurnCompletionUserTurnStopStrategy"), config_(std::move(config)) {}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::cleanup() {
  co_await BaseUserTurnStopStrategy::cleanup();
  co_await cancel_reprompt();
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::handle_user_turn_started() {
  awaited_id_.reset();
  co_await cancel_reprompt();
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::handle_user_turn_stopped() {
  awaited_id_.reset();  // a pending re-prompt stays
  co_return;
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::process_frame(FramePtr frame) {
  if (is<StartFrame>(frame)) {
    co_await configure_llm();
  } else if (auto* context = frame_cast<LLMContextFrame>(frame)) {
    // An inference answering the user makes a pending re-prompt redundant.
    awaited_id_ = context->id;
    awaited_speculation_ = context->speculation;
    co_await cancel_reprompt();
  } else if (auto* report = frame_cast<UserTurnCompletionFrame>(frame)) {
    co_await handle_report(*report);
  } else if (is<UserTurnResponseCancelFrame>(frame)) {
    awaited_id_.reset();  // the answer it was waiting for is gone
  } else if (is_any<VADUserStartedSpeakingFrame, UserStartedSpeakingFrame, ProposedUserStartedSpeakingFrame>(frame)) {
    co_await handle_user_started_speaking();
  }
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::configure_llm() {
  // Built per service: the update reaches every LLM behind a switcher, and an extension belongs to one.
  auto update = std::make_shared<LLMUpdateSettingsFrame>();
  update->reach_inactive_services = true;
  update->extensions.push_back([config = config_]() -> std::shared_ptr<LLMExtension> {
    return std::make_shared<LLMTurnCompletionExtension>(config);
  });
  co_await push_frame(update);
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::handle_user_started_speaking() {
  // The user speaking again clears the decisions, and the next inference brings its own marker.
  awaited_id_.reset();
  co_await cancel_reprompt();
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::handle_report(const UserTurnCompletionFrame& report) {
  if (!awaited_id_ || report.context_frame_id != awaited_id_) {
    // Another inference is answering the user, so a pending re-prompt would answer them twice.
    co_await cancel_reprompt();
    co_return;
  }
  bool speculation = awaited_speculation_;
  awaited_id_.reset();
  bool incomplete = report.kind == "short" || report.kind == "long";
  if (incomplete && speculation) {
    co_await cancel_user_turn_speculation();
  } else if (incomplete) {
    co_await start_reprompt(*report.kind);
  } else {
    co_await cancel_reprompt();
    co_await report_user_turn_stopped();
  }
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::start_reprompt(const std::string& kind) {
  co_await cancel_reprompt();
  bool is_short = kind == "short";
  double timeout = is_short ? config_.incomplete_short_timeout : config_.incomplete_long_timeout;
  std::string prompt = is_short ? config_.short_prompt() : config_.long_prompt();
  reprompt_task_ = create_task(reprompt_handler(timeout, std::move(prompt)), "reprompt");
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::reprompt_handler(double timeout, std::string prompt) {
  // Ends the turn the user went quiet in, and asks the LLM to re-engage them.
  co_await sleep(Seconds(timeout));
  reprompt_task_ = nullptr;
  logger::debug("{}: user quiet for {}s after an incomplete turn, re-prompting", name(), timeout);
  co_await report_user_turn_stopped();
  // The turn end runs an inference of its own for words transcribed after the turn's inference, and
  // that inference answers the user instead.
  if (!awaited_id_) {
    co_await push_frame(std::make_shared<LLMMessagesAppendFrame>(
        json::array{json::object{{"role", "developer"}, {"content", prompt}}}, true));
  }
}

Awaitable<void> LLMTurnCompletionUserTurnStopStrategy::cancel_reprompt() {
  if (reprompt_task_) co_await cancel_task(std::exchange(reprompt_task_, nullptr));
}

UserTurnStrategies filter_incomplete_user_turn_strategies(UserTurnCompletionConfig config, UserTurnStrategies base) {
  auto gate = std::make_shared<LLMTurnCompletionUserTurnStopStrategy>(std::move(config));
  // Extending a service's stop strategies adds the gate and the stop strategies given, never the defaults.
  auto given = base.stop_extension.value_or(base.stop);
  given.push_back(gate);
  base.stop_extension = std::move(given);
  base.start_extension = base.start_extension.value_or(base.start);
  base.apply_defaults();
  base.stop.push_back(gate);
  return base;
}

}  // namespace pipecat
