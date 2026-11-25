#include "pipecat/turns/classifier_turn_stop.hpp"

#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

ClassifierUserTurnStopStrategy::ClassifierUserTurnStopStrategy(std::shared_ptr<TurnCompletionClassifier> classifier)
    : ClassifierUserTurnStopStrategy(std::move(classifier), Options{}) {}

ClassifierUserTurnStopStrategy::ClassifierUserTurnStopStrategy(std::shared_ptr<TurnCompletionClassifier> classifier,
                                                               Options options)
    : BaseUserTurnStopStrategy("ClassifierUserTurnStopStrategy"),
      classifier_(std::move(classifier)),
      options_(std::move(options)) {
  if (!classifier_) throw std::invalid_argument("ClassifierUserTurnStopStrategy needs a classifier");
}

Awaitable<void> ClassifierUserTurnStopStrategy::cleanup() {
  co_await BaseUserTurnStopStrategy::cleanup();
  co_await cancel_pending();
  co_await cancel_stt_wait();
}

Awaitable<void> ClassifierUserTurnStopStrategy::handle_user_turn_started() {
  co_await cancel_pending();
  co_await cancel_stt_wait();
  turn_open_ = true;
  text_.clear();
  classified_text_.reset();
  transcript_finalized_ = false;
}

Awaitable<void> ClassifierUserTurnStopStrategy::handle_user_turn_stopped() {
  co_await cancel_pending();
  co_await cancel_stt_wait();
  turn_open_ = false;
  text_.clear();
  classified_text_.reset();
  transcript_finalized_ = false;
}

Awaitable<void> ClassifierUserTurnStopStrategy::process_frame(FramePtr frame) {
  if (auto* m = frame_cast<STTMetadataFrame>(frame)) {
    stt_timeout_ = m->ttfs_p99_latency;
  } else if (is_any<VADUserStartedSpeakingFrame, UserStartedSpeakingFrame, ProposedUserStartedSpeakingFrame>(frame)) {
    co_await handle_speech_started();
  } else if (auto* vad = frame_cast<VADUserStoppedSpeakingFrame>(frame)) {
    // The STT's p99 latency counts from when the user stopped speaking, which VAD reports stop_secs later.
    double deadline = vad->timestamp - vad->stop_secs + stt_timeout_;
    co_await handle_speech_stopped(deadline - unix_time());
  } else if (is_any<UserStoppedSpeakingFrame, ProposedUserStoppedSpeakingFrame>(frame)) {
    // These come after the transcript of the user's words; VAD's stop comes before it.
    co_await handle_speech_stopped(0.0);
  } else if (is<InterimTranscriptionFrame>(frame)) {
    transcript_finalized_ = false;  // more of the user's words are on their way
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    co_await handle_transcription(*t);
  } else if (is<TranscriptionFinalizedFrame>(frame)) {
    // The words already collected are all of them; the confirmation came without text of its own.
    transcript_finalized_ = true;
    co_await maybe_classify();
  }
}

Awaitable<void> ClassifierUserTurnStopStrategy::handle_speech_started() {
  // The controller clears the stop decisions on speech, so the turn is classified again at the next pause,
  // even without new words. A verdict still on its way is about words the user has gone past.
  user_speaking_ = true;
  classified_text_.reset();
  transcript_finalized_ = false;
  co_await cancel_pending();
  co_await cancel_stt_wait();
}

Awaitable<void> ClassifierUserTurnStopStrategy::handle_speech_stopped(double stt_wait) {
  user_speaking_ = false;
  co_await cancel_stt_wait();
  if (stt_wait > 0) stt_wait_task_ = create_task(wait_for_stt(stt_wait), "wait_for_stt");
  co_await maybe_classify();
}

Awaitable<void> ClassifierUserTurnStopStrategy::handle_transcription(const TranscriptionFrame& frame) {
  if (frame.finalized) transcript_finalized_ = true;
  if (auto words = trim(frame.text); !words.empty()) text_ = trim(text_ + " " + words);
  co_await maybe_classify();
}

Awaitable<void> ClassifierUserTurnStopStrategy::maybe_classify() {
  if (!turn_open_ || user_speaking_ || text_.empty()) co_return;
  // Until the STT finalizes the pause's words or its p99 latency passes, more of them may be on their way.
  if (stt_wait_task_ && !transcript_finalized_) co_return;
  if (text_ == classified_text_) co_return;
  co_await cancel_pending();
  classified_text_ = text_;
  classify_task_ = create_task(classify(text_), "classify");
}

Awaitable<void> ClassifierUserTurnStopStrategy::classify(std::string text) {
  std::optional<TurnClassification> result;
  std::exception_ptr error;
  try {
    result = co_await wait_for(classifier_->classify(last_assistant_message(), text),
                               Seconds(options_.classification_timeout));
  } catch (...) {
    error = std::current_exception();
  }
  classify_task_ = nullptr;
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    logger::warning("{}: no classification, leaving the turn to the others: {}", name(), exception_message(error));
    co_await report_user_turn_stopped();
    co_return;
  }
  logger::debug("{}: {} ({:.2f}) for [{}]", name(), result->choice, result->confidence, text);
  if (result->choice == "short") {
    wait_task_ = create_task(wait(options_.short_timeout), "wait");
  } else if (result->choice == "long") {
    wait_task_ = create_task(wait(options_.long_timeout), "wait");
  } else {
    co_await report_user_turn_stopped();
  }
}

Awaitable<void> ClassifierUserTurnStopStrategy::wait(double seconds) {
  co_await sleep(Seconds(seconds));
  logger::debug("{}: the user did not continue after {}s", name(), seconds);
  wait_task_ = nullptr;
  co_await report_user_turn_stopped();
}

Awaitable<void> ClassifierUserTurnStopStrategy::wait_for_stt(double seconds) {
  co_await sleep(Seconds(seconds));
  stt_wait_task_ = nullptr;
  co_await maybe_classify();
}

Awaitable<void> ClassifierUserTurnStopStrategy::cancel_pending() {
  if (classify_task_) co_await cancel_task(std::exchange(classify_task_, nullptr));
  if (wait_task_) co_await cancel_task(std::exchange(wait_task_, nullptr));
}

Awaitable<void> ClassifierUserTurnStopStrategy::cancel_stt_wait() {
  if (stt_wait_task_) co_await cancel_task(std::exchange(stt_wait_task_, nullptr));
}

std::optional<std::string> ClassifierUserTurnStopStrategy::last_assistant_message() const {
  if (!options_.context) return std::nullopt;
  auto& messages = options_.context->messages();
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    if (!it->is_object()) continue;
    auto& message = it->as_object();
    auto* role = message.if_contains("role");
    if (!role || !role->is_string() || role->as_string() != "assistant") continue;
    auto* content = message.if_contains("content");
    if (!content) return std::nullopt;
    if (content->is_string()) return std::string(content->as_string());
    if (content->is_array()) {
      std::string joined;
      for (auto& part : content->as_array()) {
        if (!part.is_object()) continue;
        auto* text = part.as_object().if_contains("text");
        if (text && text->is_string() && !text->as_string().empty()) {
          if (!joined.empty()) joined += " ";
          joined += std::string(text->as_string());
        }
      }
      return joined.empty() ? std::nullopt : std::optional<std::string>(joined);
    }
    return std::nullopt;
  }
  return std::nullopt;
}

UserTurnStrategies classifier_user_turn_strategies(std::shared_ptr<TurnCompletionClassifier> classifier,
                                                   ClassifierUserTurnStopStrategy::Options options,
                                                   UserTurnStrategies base) {
  auto strategy = std::make_shared<ClassifierUserTurnStopStrategy>(std::move(classifier), std::move(options));
  auto given = base.stop_extension.value_or(base.stop);
  given.push_back(strategy);
  base.stop_extension = std::move(given);
  base.start_extension = base.start_extension.value_or(base.start);
  base.apply_defaults();
  base.stop.push_back(strategy);
  return base;
}

}  // namespace pipecat
