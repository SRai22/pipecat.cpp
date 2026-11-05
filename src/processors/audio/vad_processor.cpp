#include "pipecat/processors/audio/vad_processor.hpp"

#include "pipecat/clocks/clocks.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
double monotonic_secs() { return monotonic_ns() / 1e9; }
}  // namespace

VADProcessor::VADProcessor(std::shared_ptr<VADAnalyzer> vad_analyzer, VADProcessorOptions options)
    : FrameProcessor({.name = options.name}, "VADProcessor"),
      analyzer_(std::move(vad_analyzer)),
      options_(std::move(options)) {}

Awaitable<void> VADProcessor::cleanup() {
  if (audio_idle_task_) co_await cancel_task(std::exchange(audio_idle_task_, nullptr));
  co_await FrameProcessor::cleanup();
  if (analyzer_) co_await analyzer_->cleanup();
}

Awaitable<void> VADProcessor::broadcast_params(VADParams params) {
  co_await broadcast_frame([params]() -> FramePtr {
    auto f = std::make_shared<SpeechControlParamsFrame>();
    f->vad_params = params;
    return f;
  });
}

Awaitable<void> VADProcessor::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  // Forward first: StartFrame must reach downstream before SpeechControlParamsFrame is broadcast, and
  // audio keeps flowing while the analysis runs.
  co_await push_frame(frame, direction);

  if (auto* start = frame_cast<StartFrame>(frame)) {
    analyzer_->set_sample_rate(start->audio_in_sample_rate);
    last_audio_time_ = monotonic_secs();
    if (options_.audio_idle_timeout > 0 && !audio_idle_task_)
      audio_idle_task_ = create_task(audio_idle_handler(), "audio_idle");
    co_await broadcast_params(analyzer_->params());
  } else if (auto* audio = frame_cast<AudioRawFrame>(frame); audio && is<InputAudioRawFrame>(frame)) {
    co_await handle_audio(*audio);
  } else if (auto* update = frame_cast<VADParamsUpdateFrame>(frame)) {
    analyzer_->set_params(update->params);
    co_await broadcast_params(update->params);
  }
}

Awaitable<void> VADProcessor::handle_audio(const AudioRawFrame& audio) {
  last_audio_time_ = monotonic_secs();
  auto state = analyzer_->analyze_audio(audio.audio);
  if (state != vad_state_ && state != VADState::Starting && state != VADState::Stopping) {
    vad_state_ = state;
    if (state == VADState::Speaking) {
      double secs = analyzer_->params().start_secs;
      co_await broadcast_frame<VADUserStartedSpeakingFrame>(secs);
    } else if (state == VADState::Quiet) {
      co_await broadcast_stopped();
    }
  }
  if (vad_state_ == VADState::Speaking && unix_time() - speech_activity_time_ >= options_.speech_activity_period) {
    speech_activity_time_ = unix_time();
    co_await broadcast_frame<UserSpeakingFrame>();
  }
}

Awaitable<void> VADProcessor::broadcast_stopped() {
  double secs = analyzer_->params().stop_secs;
  co_await broadcast_frame<VADUserStoppedSpeakingFrame>(secs);
}

Awaitable<void> VADProcessor::audio_idle_handler() {
  // A mic muted mid-speech stops the audio; without this the turn would never end.
  while (true) {
    double remaining = last_audio_time_ + options_.audio_idle_timeout - monotonic_secs();
    if (remaining > 0) {
      co_await sleep(Seconds(remaining));
      continue;
    }
    if (vad_state_ == VADState::Speaking) {
      logger::warning("{}: no audio received while speaking, forcing speech stop", name());
      vad_state_ = VADState::Quiet;
      co_await broadcast_stopped();
    }
    co_await sleep(Seconds(options_.audio_idle_timeout));
  }
}

}  // namespace pipecat
