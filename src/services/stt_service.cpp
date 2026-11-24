#include "pipecat/services/stt_service.hpp"

#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

STTService::STTService(json::object settings, STTServiceOptions options, const char* type_name)
    : AIService(std::move(settings), {.name = options.name}, type_name), options_(std::move(options)) {
  register_event_handler("on_connected");
  register_event_handler("on_disconnected");
  register_event_handler("on_connection_error");
}

std::shared_ptr<ServiceMetadataFrame> STTService::service_metadata_frame() {
  auto f = std::make_shared<STTMetadataFrame>();
  f->service_name = name();
  f->ttfs_p99_latency = options_.ttfs_p99_latency;
  return f;
}

Awaitable<void> STTService::start(std::shared_ptr<StartFrame> frame) {
  sample_rate_ = options_.sample_rate.value_or(frame->audio_in_sample_rate);
  co_return;
}

void STTService::confirm_finalize() {
  if (finalize_requested_) {
    finalize_pending_ = true;
    finalize_requested_ = false;
  }
}

Awaitable<void> STTService::push_transcription_finalized() {
  if (!finalize_pending_) co_return;
  finalize_pending_ = false;
  auto f = std::make_shared<TranscriptionFinalizedFrame>();
  f->user_id = options_.user_id;
  f->timestamp = time_now_iso8601();
  co_await push_frame(f);
}

Awaitable<void> STTService::process_frame(FramePtr frame, FrameDirection direction) {
  co_await AIService::process_frame(frame, direction);

  if (auto* audio = frame_cast<AudioRawFrame>(frame); audio && is<InputAudioRawFrame>(frame)) {
    // An unusable service sends nothing and is not billed for the audio.
    if (!muted_ && is_usable()) {
      int rate = send_sample_rate();
      auto pcm = rate > 0 && audio->sample_rate != rate ? send_resampler_.resample(audio->audio, audio->sample_rate, rate)
                                                        : audio->audio;
      if (rate > 0) audio_seconds_ += static_cast<double>(pcm.size()) / 2 / rate;
      std::exception_ptr error;
      try {
        co_await run_stt(pcm);
      } catch (...) {
        error = std::current_exception();
      }
      if (error) {
        if (is_cancellation(error)) std::rethrow_exception(error);
        co_await push_error("STT error: " + exception_message(error), error);
      }
    }
    if (options_.audio_passthrough) co_await push_frame(frame, direction);
    co_return;
  }

  if (auto* mute = frame_cast<STTMuteFrame>(frame)) {
    muted_ = mute->mute;
    logger::debug("{}: STT {}", name(), muted_ ? "muted" : "unmuted");
    // Audio is dropped while muted, so what follows must not start with the end of what came before.
    if (muted_) send_resampler_.reset();
  } else if (is<VADUserStartedSpeakingFrame>(frame)) {
    if (ttfb_timeout_task_) co_await cancel_task(std::exchange(ttfb_timeout_task_, nullptr));
    co_await on_user_started_speaking();
  } else if (is<InterruptionFrame>(frame)) {
    // As Python's _reset_stt_ttfb_state: a measurement in flight is stale after an interruption.
    co_await cancel_ttfb_timeout();
  } else if (is<VADUserStoppedSpeakingFrame>(frame)) {
    // STT TTFB: from the end of speech to the final transcript.
    co_await start_ttfb_metrics();
    if (!ttfb_timeout_task_) ttfb_timeout_task_ = create_task(ttfb_timeout_handler(), "stt_ttfb_timeout");
    co_await on_user_stopped_speaking();
  } else if (auto* u = frame_cast<STTUpdateSettingsFrame>(frame)) {
    if (u->service && u->service != this) co_await push_frame(frame, direction);
    co_return;
  }
  if (!is<STTUpdateSettingsFrame>(frame)) co_await push_frame(frame, direction);
}

UserTurnStrategies STTService::recommended_user_turn_strategies(bool enable_interruptions) const {
  if (!options_.enable_eager_end_of_turn) return external_user_turn_strategies(enable_interruptions);
  return eager_user_turn_strategies(options_.eager_match_policy, 5.0, enable_interruptions);
}

Awaitable<void> STTService::push_eager_end_of_turn(const std::string& transcript, std::optional<std::string> language,
                                                   json::value result) {
  if (!options_.enable_eager_end_of_turn) co_return;
  eager_end_of_turn_pending_ = true;
  auto f = std::make_shared<EagerTranscriptionFrame>();
  f->text = transcript;
  f->user_id = options_.user_id;
  f->timestamp = time_now_iso8601();
  f->language = std::move(language);
  f->result = std::move(result);
  co_await push_frame(f);
}

Awaitable<void> STTService::cancel_eager_end_of_turn() {
  if (!eager_end_of_turn_pending_) co_return;
  eager_end_of_turn_pending_ = false;
  co_await push_frame(std::make_shared<UserTurnResponseCancelFrame>());
}

Awaitable<void> STTService::cancel_ttfb_timeout() {
  if (ttfb_timeout_task_) co_await cancel_task(std::exchange(ttfb_timeout_task_, nullptr));
  co_await cancel_ttfb_metrics();
}

Awaitable<void> STTService::cleanup() {
  if (ttfb_timeout_task_) co_await cancel_task(std::exchange(ttfb_timeout_task_, nullptr));
  co_await AIService::cleanup();
}

Awaitable<void> STTService::ttfb_timeout_handler() {
  // Without a confirmed finalization, the last transcript within the p99
  // window is taken as the final one.
  co_await sleep(Seconds(options_.ttfs_p99_latency));
  ttfb_timeout_task_ = nullptr;
  co_await stop_ttfb_metrics();
}

Awaitable<void> STTService::push_frame(FramePtr frame, FrameDirection direction) {
  if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    if (finalize_pending_) {
      t->finalized = true;
      finalize_pending_ = false;
    }
    if (t->finalized) {
      co_await stop_ttfb_metrics();
      if (ttfb_timeout_task_) co_await cancel_task(std::exchange(ttfb_timeout_task_, nullptr));
    }
    if (audio_seconds_ > 0) {
      co_await start_stt_usage_metrics(STTUsage{audio_seconds_});
      audio_seconds_ = 0;
    }
  }
  co_await AIService::push_frame(frame, direction);
}

std::optional<TranscriptionSpeaker> STTService::speaker_for(const std::optional<std::string>& label) {
  if (!label) return std::nullopt;
  for (auto& speaker : speakers_)
    if (speaker.label == *label) return speaker;
  speakers_.push_back({*label, static_cast<int>(speakers_.size()) + 1});
  return speakers_.back();
}

Awaitable<void> STTService::push_transcription(const std::string& text, std::optional<std::string> language,
                                               json::value result, std::optional<TranscriptionSpeaker> speaker) {
  auto f = std::make_shared<TranscriptionFrame>(text, options_.user_id, time_now_iso8601(), std::move(language));
  f->result = std::move(result);
  f->speaker = std::move(speaker);
  co_await push_frame(f);
}

Awaitable<void> STTService::push_interim_transcription(const std::string& text, std::optional<std::string> language,
                                                       json::value result, std::optional<TranscriptionSpeaker> speaker) {
  auto f = std::make_shared<InterimTranscriptionFrame>(text, options_.user_id, time_now_iso8601(), std::move(language));
  f->result = std::move(result);
  f->speaker = std::move(speaker);
  co_await push_frame(f);
}

}  // namespace pipecat
