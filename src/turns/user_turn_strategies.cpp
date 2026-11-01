#include "pipecat/turns/user_turn_strategies.hpp"

#include <algorithm>
#include <sstream>

namespace pipecat {

Awaitable<void> BaseUserTurnStrategy::setup(const FrameProcessorSetup& setup) {
  co_await BaseObject::setup(*setup.task_manager);
}

Awaitable<void> BaseUserTurnStrategy::push_frame(FramePtr frame, FrameDirection direction) {
  if (listener_) co_await listener_->on_strategy_push_frame(std::move(frame), direction);
}

Awaitable<void> BaseUserTurnStrategy::broadcast_frame(std::function<FramePtr()> make) {
  if (listener_) co_await listener_->on_strategy_broadcast_frame(std::move(make));
}

Awaitable<void> BaseUserTurnStartStrategy::report_user_turn_started(std::optional<bool> enable_interruptions,
                                                                    std::optional<bool> enable_user_speaking_frames) {
  if (!listener_) co_return;
  co_await listener_->on_user_turn_started(
      this, {enable_interruptions.value_or(enable_interruptions_), enable_user_speaking_frames.value_or(true)});
}

Awaitable<void> BaseUserTurnStartStrategy::trigger_reset_aggregation() {
  if (listener_) co_await listener_->on_reset_aggregation(this);
}

Awaitable<void> BaseUserTurnStopStrategy::report_user_turn_stopped(bool enable_user_speaking_frames) {
  if (listener_) co_await listener_->on_user_turn_stopped(this, {enable_user_speaking_frames});
}

//
// Start strategies
//

Awaitable<void> VADUserTurnStartStrategy::process_frame(FramePtr frame) {
  if (is<VADUserStartedSpeakingFrame>(frame)) co_await report_user_turn_started();
}

Awaitable<void> TranscriptionUserTurnStartStrategy::process_frame(FramePtr frame) {
  if ((use_interim_ && is<InterimTranscriptionFrame>(frame)) || is<TranscriptionFrame>(frame))
    co_await report_user_turn_started();
}

Awaitable<void> MinWordsUserTurnStartStrategy::process_frame(FramePtr frame) {
  if (is<BotStartedSpeakingFrame>(frame)) {
    bot_speaking_ = true;
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_speaking_ = false;
  } else if (is<TranscriptionFrame>(frame) || (use_interim_ && is<InterimTranscriptionFrame>(frame))) {
    int min_words = bot_speaking_ ? min_words_ : 1;
    std::istringstream words(frame_cast<TextFrame>(frame)->text);
    int count = 0;
    for (std::string w; words >> w;) ++count;
    logger::debug("{} should_trigger={} num_spoken_words={} min_words={} bot_speaking={}", name(), count >= min_words,
                  count, min_words, bot_speaking_);
    if (count >= min_words) {
      co_await report_user_turn_started();
    } else {
      co_await trigger_reset_aggregation();
    }
  }
}

Awaitable<void> ExternalUserTurnStartStrategy::process_frame(FramePtr frame) {
  if (is<ProposedUserStartedSpeakingFrame>(frame)) {
    co_await report_user_turn_started();
  } else if (is<UserStartedSpeakingFrame>(frame)) {
    // Already announced elsewhere: adopt the turn without announcing it again.
    co_await report_user_turn_started(false, false);
  }
}

//
// SpeechTimeoutUserTurnStopStrategy
//

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::handle_user_turn_started() {
  // The VAD state is live, not per turn: a turn can start while the user is
  // still speaking, and VAD only reports a start after a stop.
  co_await reset(false);
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::handle_user_turn_stopped() { co_await reset(true); }

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::reset(bool clear_vad_user_speaking) {
  text_.clear();
  if (clear_vad_user_speaking) vad_user_speaking_ = false;
  co_await discard_pending_end_of_turn();
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::discard_pending_end_of_turn() {
  transcript_finalized_ = false;
  vad_stopped_ = false;
  user_speech_wait_done_ = false;
  stt_wait_done_ = false;
  co_await cancel_all_tasks();
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::cleanup() {
  co_await BaseUserTurnStopStrategy::cleanup();
  co_await cancel_all_tasks();
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::process_frame(FramePtr frame) {
  if (auto* m = frame_cast<STTMetadataFrame>(frame)) {
    stt_timeout_ = m->ttfs_p99_latency;
  } else if (is<VADUserStartedSpeakingFrame>(frame)) {
    vad_user_speaking_ = true;
    co_await discard_pending_end_of_turn();
  } else if (auto* stopped = frame_cast<VADUserStoppedSpeakingFrame>(frame)) {
    vad_user_speaking_ = false;
    stop_secs_ = stopped->stop_secs;
    vad_stopped_ = true;
    co_await restart_user_speech_timer();
    stt_wait_done_ = false;
    double effective_stt_wait = std::max(0.0, stt_timeout_ - stop_secs_);
    if (transcript_finalized_ || effective_stt_wait <= 0) {
      stt_wait_done_ = true;
    } else {
      stt_timeout_task_ = create_task(stt_timeout_handler(effective_stt_wait), "stt_timeout");
    }
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    text_ += t->text;
    if (t->finalized) {
      transcript_finalized_ = true;
      // STT says nothing more is coming: no need for the safety net.
      if (!stt_wait_done_) {
        stt_wait_done_ = true;
        if (stt_timeout_task_) co_await cancel_task(std::exchange(stt_timeout_task_, nullptr));
      }
    }
    if (user_speech_wait_done_ && stt_wait_done_) {
      co_await maybe_report_user_turn_stopped();
      co_return;
    }
    // A transcript without a VAD stop: measure inactivity since it.
    if (!vad_user_speaking_ && !vad_stopped_) {
      stt_wait_done_ = true;
      co_await restart_user_speech_timer();
    }
  } else if (is<InterimTranscriptionFrame>(frame)) {
    // More transcription is on the way, so an earlier final no longer covers it all.
    transcript_finalized_ = false;
  }
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::restart_user_speech_timer() {
  if (user_speech_timeout_task_) co_await cancel_task(std::exchange(user_speech_timeout_task_, nullptr));
  user_speech_wait_done_ = false;
  user_speech_timeout_task_ = create_task(user_speech_timeout_handler(user_speech_timeout_), "user_speech_timeout");
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::user_speech_timeout_handler(double timeout) {
  co_await sleep(Seconds(timeout));
  user_speech_timeout_task_ = nullptr;
  user_speech_wait_done_ = true;
  co_await maybe_report_user_turn_stopped();
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::stt_timeout_handler(double timeout) {
  co_await sleep(Seconds(timeout));
  stt_timeout_task_ = nullptr;
  stt_wait_done_ = true;
  co_await maybe_report_user_turn_stopped();
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::maybe_report_user_turn_stopped() {
  if (vad_user_speaking_) co_return;
  if (wait_for_transcript_ && text_.empty()) co_return;
  if (user_speech_wait_done_ && stt_wait_done_) co_await report_user_turn_stopped();
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::cancel_all_tasks() {
  if (user_speech_timeout_task_) co_await cancel_task(std::exchange(user_speech_timeout_task_, nullptr));
  if (stt_timeout_task_) co_await cancel_task(std::exchange(stt_timeout_task_, nullptr));
}

//
// ExternalUserTurnStopStrategy
//

Awaitable<void> ExternalUserTurnStopStrategy::handle_user_turn_started() {
  co_await reset();
  turn_open_ = true;
}

Awaitable<void> ExternalUserTurnStopStrategy::handle_user_turn_stopped() {
  co_await reset();
  turn_open_ = false;
}

Awaitable<void> ExternalUserTurnStopStrategy::reset() {
  text_.clear();
  user_speaking_ = false;
  seen_interim_results_ = false;
  turn_announced_elsewhere_ = false;
  decided_ = false;
  if (transcript_task_) co_await cancel_task(std::exchange(transcript_task_, nullptr));
}

Awaitable<void> ExternalUserTurnStopStrategy::cleanup() {
  co_await BaseUserTurnStopStrategy::cleanup();
  if (transcript_task_) co_await cancel_task(std::exchange(transcript_task_, nullptr));
}

Awaitable<void> ExternalUserTurnStopStrategy::process_frame(FramePtr frame) {
  if (is<ProposedUserStartedSpeakingFrame>(frame) || is<UserStartedSpeakingFrame>(frame)) {
    user_speaking_ = true;
    decided_ = false;
    turn_announced_elsewhere_ = is<UserStartedSpeakingFrame>(frame);
  } else if (is<ProposedUserStoppedSpeakingFrame>(frame) || is<UserStoppedSpeakingFrame>(frame)) {
    user_speaking_ = false;
    turn_announced_elsewhere_ = is<UserStoppedSpeakingFrame>(frame);
    co_await maybe_report_user_turn_stopped();
  } else if (is<VADUserStartedSpeakingFrame>(frame)) {
    // The controller clears decisions on any speech, so decide again after it.
    decided_ = false;
  } else if (is<VADUserStoppedSpeakingFrame>(frame)) {
    co_await maybe_report_user_turn_stopped();
  } else if (is<InterimTranscriptionFrame>(frame)) {
    seen_interim_results_ = true;
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    text_ += t->text;
    seen_interim_results_ = false;
    decided_ = false;
    if (transcript_task_) co_await cancel_task(std::exchange(transcript_task_, nullptr));
    transcript_task_ = create_task(transcript_timer_handler(), "transcript_timer");
  }
}

Awaitable<void> ExternalUserTurnStopStrategy::transcript_timer_handler() {
  co_await sleep(Seconds(timeout_));
  transcript_task_ = nullptr;
  if (turn_open_) co_await maybe_report_user_turn_stopped();
}

Awaitable<void> ExternalUserTurnStopStrategy::maybe_report_user_turn_stopped() {
  if (user_speaking_ || decided_) co_return;
  if (!wait_for_transcript_ || (!seen_interim_results_ && !text_.empty())) co_await report();
}

Awaitable<void> ExternalUserTurnStopStrategy::report() {
  logger::debug("{}: {}", name(),
                turn_announced_elsewhere_ ? "adopting a user turn stop decided elsewhere"
                                          : "resolving a proposed user turn stop");
  decided_ = true;
  co_await report_user_turn_stopped(!turn_announced_elsewhere_);
}

//
// Containers
//

void UserTurnStrategies::apply_defaults() {
  if (start.empty())
    start = {std::make_shared<VADUserTurnStartStrategy>(), std::make_shared<TranscriptionUserTurnStartStrategy>()};
  if (stop.empty()) stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>()};
}

UserTurnStrategies external_user_turn_strategies(bool enable_interruptions) {
  UserTurnStrategies s;
  s.start = {std::make_shared<ExternalUserTurnStartStrategy>(enable_interruptions)};
  s.stop = {std::make_shared<ExternalUserTurnStopStrategy>()};
  return s;
}

}  // namespace pipecat
