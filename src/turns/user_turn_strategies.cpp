#include "pipecat/turns/user_turn_strategies.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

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

Awaitable<void> BaseUserTurnStopStrategy::report_user_turn_stopped(bool enable_user_speaking_frames,
                                                                   bool confirms_speculation) {
  if (listener_) co_await listener_->on_user_turn_stopped(this, {enable_user_speaking_frames, confirms_speculation});
}

Awaitable<void> BaseUserTurnStopStrategy::start_user_turn_speculation(UserTurnSpeculation speculation) {
  if (listener_) co_await listener_->on_user_turn_speculation_started(this, std::move(speculation));
}

Awaitable<void> BaseUserTurnStopStrategy::cancel_user_turn_speculation() {
  if (listener_) co_await listener_->on_user_turn_speculation_cancelled(this);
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
    int count = count_spoken_words(frame_cast<TextFrame>(frame)->text);
    logger::debug("{} should_trigger={} num_spoken_words={} min_words={} bot_speaking={}", name(), count >= min_words,
                  count, min_words, bot_speaking_);
    if (count >= min_words) {
      co_await report_user_turn_started();
    } else {
      co_await trigger_reset_aggregation();
    }
  }
}

BackchannelUserTurnStartStrategy::BackchannelUserTurnStartStrategy(std::shared_ptr<BaseBackchannelDetector> detector,
                                                                   BackchannelParams params, bool enable_interruptions)
    : BaseUserTurnStartStrategy(enable_interruptions, "BackchannelUserTurnStartStrategy"),
      detector_(detector ? std::move(detector) : std::make_shared<BackchannelDetector>()),
      params_(params) {}

Awaitable<void> BackchannelUserTurnStartStrategy::process_frame(FramePtr frame) {
  if (is<BotStartedSpeakingFrame>(frame)) {
    bot_started();
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_stopped();
    // Still talking when the bot finished: the floor is the user's.
    if (user_speaking_ && overlap_ == Overlap::Pending) co_await report_user_turn_started();
  } else if (is<VADUserStartedSpeakingFrame>(frame)) {
    user_speaking_ = true;
    speech_secs_ = 0;
    // VAD reports speech late: the model's verdict on its first moments still counts.
    if (heard_ - voiced_at_ > BaseBackchannelDetector::SAMPLE_RATE / 2) backchannel_ = 0;
    held_ = nullptr;
    // Speech within an open turn is that turn's, never a backchannel.
    overlap_ = bot_speaking_ && !turn_active_ ? Overlap::Pending : Overlap::None;
    if (!bot_speaking_) co_await report_user_turn_started();
  } else if (is<VADUserStoppedSpeakingFrame>(frame)) {
    user_speaking_ = false;
    if (overlap_ == Overlap::Pending) co_await judge();
  } else if (auto* audio = frame_cast<InputAudioRawFrame>(frame)) {
    co_await handle_audio(*audio);
  } else if (is_any<TranscriptionFrame, InterimTranscriptionFrame>(frame)) {
    co_await handle_transcription(frame);
  }
}

Awaitable<void> BackchannelUserTurnStartStrategy::judge() {
  overlap_ = backchannel_ >= params_.backchannel_threshold ? Overlap::Backchannel : Overlap::Unsure;
  if (held_) co_await handle_transcription(std::exchange(held_, nullptr));
}

Awaitable<void> BackchannelUserTurnStartStrategy::handle_transcription(FramePtr frame) {
  auto* final_text = frame_cast<TranscriptionFrame>(frame);
  if (overlap_ == Overlap::Backchannel) {
    // Not part of the user's turn: drop it from the aggregation.
    co_await trigger_reset_aggregation();
    if (!final_text) co_return;
    auto backchannel = std::make_shared<UserBackchannelFrame>();
    backchannel->text = final_text->text;
    backchannel->user_id = final_text->user_id;
    backchannel->timestamp = final_text->timestamp;
    overlap_ = Overlap::None;
    co_await push_frame(backchannel);
  } else if (overlap_ == Overlap::Unsure) {
    if (final_text) co_await report_user_turn_started();
  } else if (overlap_ == Overlap::Pending) {
    if (final_text) held_ = frame;
  } else if (!bot_speaking_) {
    co_await report_user_turn_started();
  }
}

Awaitable<void> BackchannelUserTurnStartStrategy::handle_audio(const InputAudioRawFrame& frame) {
  constexpr int rate = BaseBackchannelDetector::SAMPLE_RATE;
  constexpr int chunk = BaseBackchannelDetector::CHUNK_SAMPLES;
  constexpr int frame_samples = chunk / BaseBackchannelDetector::FRAMES_PER_CHUNK;
  if (frame.sample_rate <= 0 || frame.num_channels <= 0) co_return;

  // The first channel only.
  std::string mono;
  const size_t stride = 2 * static_cast<size_t>(frame.num_channels);
  for (size_t i = 0; i + 2 <= frame.audio.size(); i += stride) mono.append(frame.audio, i, 2);
  if (frame.sample_rate != rate) mono = resampler_.resample(mono, frame.sample_rate, rate);
  for (size_t i = 0; i + 2 <= mono.size(); i += 2) {
    int16_t s;
    std::memcpy(&s, mono.data() + i, 2);
    samples_.push_back(s / 32768.0f);
  }

  // The model hears all the audio, not just the overlaps: it is a streaming model.
  while (samples_.size() >= static_cast<size_t>(chunk)) {
    std::vector<float> input(samples_.begin(), samples_.begin() + chunk);
    samples_.erase(samples_.begin(), samples_.begin() + chunk);
    std::array<BackchannelBotState, BaseBackchannelDetector::FRAMES_PER_CHUNK> bot;
    for (auto& state : bot) {
      heard_ += frame_samples;
      auto since = [&](const std::optional<long>& at) { return at ? static_cast<double>(heard_ - *at) / rate : 5.0; };
      state = {bot_speaking_, since(bot_onset_), since(bot_resumed_), since(bot_stop_)};
    }

    BackchannelPrediction p;
    try {
      p = detector_->predict(input, bot);
    } catch (const std::exception& e) {
      // Left unjudged, the speech starts the turn at its transcription.
      logger::error("{}: backchannel detection failed: {}", name(), e.what());
      continue;
    }
    if (p.voice >= 0.5f) {
      backchannel_ = p.backchannel;
      voiced_at_ = heard_;
    }
    if (overlap_ == Overlap::None || !user_speaking_) continue;
    speech_secs_ += static_cast<double>(chunk) / rate;
    if (p.floor >= params_.floor_threshold) {
      logger::debug("{}: the user takes the floor ({:.2f})", name(), p.floor);
      overlap_ = Overlap::None;
      co_await report_user_turn_started();
    } else if (overlap_ == Overlap::Pending && speech_secs_ >= params_.backstop_secs) {
      co_await judge();
    }
  }
}

// shortcut: the strategy sees only BotStarted/StoppedSpeaking, so the bot's last 200 ms pause is taken to be
// the gap between utterances; watch the output audio if pauses inside an utterance turn out to matter.
void BackchannelUserTurnStartStrategy::bot_started() {
  if (bot_speaking_) return;
  bot_speaking_ = true;
  bot_onset_ = heard_;
  if (bot_stop_ && heard_ - *bot_stop_ >= BaseBackchannelDetector::SAMPLE_RATE / 5) bot_resumed_ = heard_;
}

void BackchannelUserTurnStartStrategy::bot_stopped() {
  if (!bot_speaking_) return;
  bot_speaking_ = false;
  bot_stop_ = heard_;
}

Awaitable<void> BackchannelUserTurnStartStrategy::handle_user_turn_started() {
  turn_active_ = true;
  overlap_ = Overlap::None;
  held_ = nullptr;
  co_return;
}

Awaitable<void> BackchannelUserTurnStartStrategy::handle_user_turn_stopped() {
  turn_active_ = false;
  overlap_ = Overlap::None;
  held_ = nullptr;
  co_return;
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
    if (t->finalized) co_await handle_transcription_finalized();
    if (user_speech_wait_done_ && stt_wait_done_) {
      co_await maybe_report_user_turn_stopped();
      co_return;
    }
    // A transcript without a VAD stop: measure inactivity since it.
    if (!vad_user_speaking_ && !vad_stopped_) {
      stt_wait_done_ = true;
      co_await restart_user_speech_timer();
    }
  } else if (is<TranscriptionFinalizedFrame>(frame)) {
    co_await handle_transcription_finalized();
    // If the other wait is already done too, the turn was waiting on this.
    co_await maybe_report_user_turn_stopped();
  } else if (is<InterimTranscriptionFrame>(frame)) {
    // More transcription is on the way, so an earlier final no longer covers it all.
    transcript_finalized_ = false;
  }
}

Awaitable<void> SpeechTimeoutUserTurnStopStrategy::handle_transcription_finalized() {
  transcript_finalized_ = true;
  // STT says nothing more is coming: no need for the safety net.
  if (!stt_wait_done_) {
    stt_wait_done_ = true;
    if (stt_timeout_task_) co_await cancel_task(std::exchange(stt_timeout_task_, nullptr));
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
// TurnAnalyzerUserTurnStopStrategy
//

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::setup(const FrameProcessorSetup& setup) {
  co_await BaseUserTurnStrategy::setup(setup);
  analyzer_->set_sample_rate(setup.audio_in_sample_rate);
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::handle_user_turn_started() {
  // Whether the user is speaking belongs to the user, not the turn; VAD reports transitions only.
  text_.clear();
  co_await discard_pending_end_of_turn();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::handle_user_turn_stopped() {
  text_.clear();
  co_await discard_pending_end_of_turn();
  // Drop buffered speech so a stale silence timer can't fire a phantom end of turn.
  analyzer_->clear();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::discard_pending_end_of_turn() {
  turn_complete_ = false;
  transcript_finalized_ = false;
  timeout_expired_ = false;
  vad_stopped_ = false;
  co_await cancel_timeout();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::cancel_timeout() {
  if (timeout_task_) co_await cancel_task(std::exchange(timeout_task_, nullptr));
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::cleanup() {
  co_await BaseUserTurnStopStrategy::cleanup();
  co_await analyzer_->cleanup();
  co_await cancel_timeout();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::process_frame(FramePtr frame) {
  if (auto* m = frame_cast<STTMetadataFrame>(frame)) {
    stt_timeout_ = m->ttfs_p99_latency;
  } else if (auto* started = frame_cast<VADUserStartedSpeakingFrame>(frame)) {
    analyzer_->update_vad_start_secs(started->start_secs);
    vad_user_speaking_ = true;
    co_await discard_pending_end_of_turn();
  } else if (auto* stopped = frame_cast<VADUserStoppedSpeakingFrame>(frame)) {
    co_await handle_vad_stopped(*stopped);
  } else if (auto* audio = frame_cast<InputAudioRawFrame>(frame)) {
    co_await handle_input_audio(*audio);
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    co_await handle_transcription(*t);
  } else if (is<TranscriptionFinalizedFrame>(frame)) {
    transcript_finalized_ = true;
    co_await maybe_report_user_turn_stopped();
  } else if (is<InterimTranscriptionFrame>(frame)) {
    // More transcription is on the way, so an earlier final no longer covers it all.
    transcript_finalized_ = false;
  }
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::push_prediction(MetricsDataPtr metrics) {
  if (!metrics) co_return;
  // Built first: GCC 13 crashes on a braced list building a vector as a coroutine argument.
  std::vector<MetricsDataPtr> data;
  data.push_back(std::move(metrics));
  co_await push_frame(std::make_shared<MetricsFrame>(std::move(data)));
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::handle_input_audio(const InputAudioRawFrame& frame) {
  // A silence timeout inside the analyzer completes the turn without a model run.
  if (analyzer_->append_audio(frame.audio, vad_user_speaking_) != EndOfTurnState::Complete) co_return;
  auto [state, metrics] = co_await analyzer_->analyze_end_of_turn();
  co_await push_prediction(std::move(metrics));
  turn_complete_ = true;
  co_await maybe_report_user_turn_stopped();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::handle_vad_stopped(const VADUserStoppedSpeakingFrame& frame) {
  vad_user_speaking_ = false;
  stop_secs_ = frame.stop_secs;
  vad_stopped_ = true;
  // The STT latency budget runs from when the user actually stopped, which VAD
  // reports stop_secs later; an absolute deadline keeps the wait fixed however
  // long the model takes.
  double stt_deadline = frame.timestamp - frame.stop_secs + stt_timeout_;
  auto [state, metrics] = co_await analyzer_->analyze_end_of_turn();
  co_await push_prediction(std::move(metrics));
  turn_complete_ = state == EndOfTurnState::Complete;
  co_await cancel_timeout();
  timeout_expired_ = false;
  timeout_task_ = create_task(timeout_handler(std::max(0.0, stt_deadline - unix_time())), "turn_analyzer_timeout");
  // A finalized transcript may have arrived while the model ran.
  co_await maybe_report_user_turn_stopped();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::handle_transcription(const TranscriptionFrame& frame) {
  text_ = frame.text;
  if (frame.finalized) {
    transcript_finalized_ = true;
    co_await maybe_report_user_turn_stopped();
  } else if (timeout_expired_ && turn_complete_) {
    // The transcript was slower than the STT budget: the turn can stop now.
    co_await report_user_turn_stopped();
    co_return;
  }
  // A transcript with no VAD stop at all: wait for inactivity, assuming the turn is complete.
  if (!vad_user_speaking_ && !vad_stopped_) {
    co_await cancel_timeout();
    turn_complete_ = true;
    timeout_task_ = create_task(timeout_handler(std::max(0.0, stt_timeout_ - stop_secs_)), "turn_analyzer_timeout");
  }
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::timeout_handler(double timeout) {
  co_await sleep(Seconds(timeout));
  timeout_task_ = nullptr;
  timeout_expired_ = true;
  co_await maybe_report_user_turn_stopped();
}

Awaitable<void> TurnAnalyzerUserTurnStopStrategy::maybe_report_user_turn_stopped() {
  if (!turn_complete_) co_return;
  if (!wait_for_transcript_) {
    co_await cancel_timeout();
    co_await report_user_turn_stopped();
    co_return;
  }
  if (text_.empty()) co_return;
  if (transcript_finalized_) {
    co_await cancel_timeout();
    co_await report_user_turn_stopped();
  } else if (!timeout_task_) {
    co_await report_user_turn_stopped();
  }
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
    if (t->finalized) {
      // No more text is coming for this speech.
      co_await maybe_report_user_turn_stopped();
    } else {
      transcript_task_ = create_task(transcript_timer_handler(), "transcript_timer");
    }
  } else if (is<TranscriptionFinalizedFrame>(frame)) {
    // A finalization confirmed after its text arrived brings no new text, so a decided turn stays so.
    seen_interim_results_ = false;
    if (transcript_task_) co_await cancel_task(std::exchange(transcript_task_, nullptr));
    co_await maybe_report_user_turn_stopped();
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
// Eager end of turn
//

std::string NormalizedMatch::normalize(const std::string& text) {
  std::string out;
  bool space = false;
  auto byte = [&](size_t i) { return i < text.size() ? static_cast<unsigned char>(text[i]) : 0; };
  for (size_t i = 0; i < text.size(); ++i) {
    unsigned char c = byte(i);
    // Apostrophes are dropped, so "it's" matches "its": ' and the UTF-8 forms of U+2019 and U+02BC.
    if (c == 0x27) continue;
    if (c == 0xE2 && byte(i + 1) == 0x80 && byte(i + 2) == 0x99) {
      i += 2;
      continue;
    }
    if (c == 0xCA && byte(i + 1) == 0xBC) {
      ++i;
      continue;
    }
    if (std::isalnum(c) || c >= 0x80) {
      if (space && !out.empty()) out += ' ';
      space = false;
      out += static_cast<char>(c >= 0x80 ? c : std::tolower(c));
    } else {
      space = true;  // Punctuation and whitespace collapse to one space.
    }
  }
  return out;
}

bool NormalizedMatch::matches(const std::string& eager, const std::string& final) const {
  return normalize(eager) == normalize(final);
}

Awaitable<void> EagerUserTurnStopStrategy::process_frame(FramePtr frame) {
  if (auto* eager = frame_cast<EagerTranscriptionFrame>(frame)) {
    co_await speculate(*eager);
  } else if (is<UserTurnResponseCancelFrame>(frame)) {
    // The service withdrew its prediction; its frame reaches every consumer on its own.
    co_await take_speculation();
    confirmed_.reset();
  } else if (is_any<VADUserStartedSpeakingFrame, UserStartedSpeakingFrame, ProposedUserStartedSpeakingFrame>(frame)) {
    // Speech voids the turn's answer, and the confirmation of the speculation that gave it.
    confirmed_.reset();
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    committed_parts_.push_back({t->text, t->includes_inter_frame_spaces});
  }
  co_await ExternalUserTurnStopStrategy::process_frame(frame);
}

Awaitable<void> EagerUserTurnStopStrategy::cleanup() {
  co_await ExternalUserTurnStopStrategy::cleanup();
  if (speculation_timeout_task_) co_await cancel_task(std::exchange(speculation_timeout_task_, nullptr));
}

Awaitable<void> EagerUserTurnStopStrategy::report_user_turn_stopped(bool enable_user_speaking_frames,
                                                                    bool confirms_speculation) {
  auto speculation = co_await take_speculation();
  if (!speculation) speculation = confirmed_;
  if (!speculation) {
    co_await BaseUserTurnStopStrategy::report_user_turn_stopped(enable_user_speaking_frames, confirms_speculation);
    co_return;
  }
  auto committed = concatenate_aggregated_text(committed_parts_);
  if (match_policy_->matches(speculation->text, committed)) {
    logger::debug("{}: eager end of turn held, keeping the speculative response", name());
    confirmed_ = speculation;
    // Inference already ran on the eager transcript; the UserStoppedSpeakingFrame this turn
    // end emits releases the response, and the flag stops a second inference.
    co_await BaseUserTurnStopStrategy::report_user_turn_stopped(enable_user_speaking_frames, true);
    co_return;
  }
  logger::debug("{}: eager end of turn missed, discarding the speculative response (eager: [{}], committed: [{}])",
                name(), speculation->text, committed);
  confirmed_.reset();
  co_await cancel_user_turn_speculation();
  // The committed transcript needs an inference of its own, which the controller runs.
  co_await BaseUserTurnStopStrategy::report_user_turn_stopped(enable_user_speaking_frames, false);
}

Awaitable<void> EagerUserTurnStopStrategy::reset() {
  auto speculation = co_await take_speculation();
  confirmed_.reset();
  committed_parts_.clear();
  co_await ExternalUserTurnStopStrategy::reset();
  if (speculation) {
    // The turn ended without resolving the speculation (stop watchdog, interruption, session
    // end); nothing else would withdraw it.
    logger::debug("{}: turn ended unresolved, discarding the speculative response", name());
    co_await cancel_user_turn_speculation();
  }
}

Awaitable<void> EagerUserTurnStopStrategy::speculate(const EagerTranscriptionFrame& frame) {
  UserTurnSpeculation speculation{frame.text};
  speculation_ = speculation;
  confirmed_.reset();
  committed_parts_.clear();
  if (speculation_timeout_task_) co_await cancel_task(std::exchange(speculation_timeout_task_, nullptr));
  speculation_timeout_task_ = create_task(speculation_timeout_handler(++speculation_id_), "speculation_timeout");
  logger::debug("{}: speculating on eager end of turn: [{}]", name(), speculation.text);
  co_await start_user_turn_speculation(speculation);
}

Awaitable<void> EagerUserTurnStopStrategy::speculation_timeout_handler(uint64_t id) {
  co_await sleep(Seconds(speculation_timeout_));
  speculation_timeout_task_ = nullptr;
  if (!speculation_ || id != speculation_id_) co_return;
  logger::debug("{}: eager end of turn unresolved after {}s, discarding the speculative response", name(),
                speculation_timeout_);
  speculation_.reset();
  co_await cancel_user_turn_speculation();
}

Awaitable<std::optional<UserTurnSpeculation>> EagerUserTurnStopStrategy::take_speculation() {
  auto speculation = std::exchange(speculation_, std::nullopt);
  if (speculation_timeout_task_) co_await cancel_task(std::exchange(speculation_timeout_task_, nullptr));
  co_return speculation;
}

//
// Containers
//

std::vector<std::shared_ptr<BaseUserTurnStartStrategy>> default_user_turn_start_strategies() {
  return {std::make_shared<VADUserTurnStartStrategy>(), std::make_shared<TranscriptionUserTurnStartStrategy>()};
}

std::vector<std::shared_ptr<BaseUserTurnStopStrategy>> default_user_turn_stop_strategies() {
  return {std::make_shared<TurnAnalyzerUserTurnStopStrategy>(std::make_shared<LocalSmartTurnAnalyzerV3>())};
}

void UserTurnStrategies::apply_defaults() {
  if (start.empty())
    start = {std::make_shared<VADUserTurnStartStrategy>(), std::make_shared<TranscriptionUserTurnStartStrategy>()};
  if (stop.empty()) stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>()};
}

UserTurnStrategies UserTurnStrategies::merge_with(const std::optional<UserTurnStrategies>& recommended,
                                                  const UserTurnStrategiesParams& params) const {
  auto merge = [](auto own, const auto& extension, MergeMode mode, const auto* recommended_list, auto defaults) {
    if (mode == MergeMode::Replace) return own;
    auto merged = recommended_list && !recommended_list->empty() ? *recommended_list : defaults();
    const auto& added = extension ? *extension : own;
    merged.insert(merged.end(), added.begin(), added.end());
    return merged;
  };
  UserTurnStrategies out;
  out.start = merge(start, start_extension, params.start_merge_mode, recommended ? &recommended->start : nullptr,
                    [] { return std::vector<std::shared_ptr<BaseUserTurnStartStrategy>>{std::make_shared<VADUserTurnStartStrategy>(), std::make_shared<TranscriptionUserTurnStartStrategy>()}; });
  out.stop = merge(stop, stop_extension, params.stop_merge_mode, recommended ? &recommended->stop : nullptr,
                   [] { return std::vector<std::shared_ptr<BaseUserTurnStopStrategy>>{std::make_shared<SpeechTimeoutUserTurnStopStrategy>()}; });
  out.start_mode = start_mode;
  out.stop_mode = stop_mode;
  return out;
}

UserTurnStrategies eager_user_turn_strategies(std::shared_ptr<EagerMatchPolicy> match_policy,
                                              double speculation_timeout, bool enable_interruptions) {
  UserTurnStrategies s;
  s.start = {std::make_shared<ExternalUserTurnStartStrategy>(enable_interruptions)};
  s.stop = {std::make_shared<EagerUserTurnStopStrategy>(std::move(match_policy), speculation_timeout)};
  return s;
}

UserTurnStrategies external_user_turn_strategies(bool enable_interruptions) {
  UserTurnStrategies s;
  s.start = {std::make_shared<ExternalUserTurnStartStrategy>(enable_interruptions)};
  s.stop = {std::make_shared<ExternalUserTurnStopStrategy>()};
  return s;
}

}  // namespace pipecat
