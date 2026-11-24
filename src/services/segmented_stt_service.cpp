#include "pipecat/services/segmented_stt_service.hpp"

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/transports/websocket/connection.hpp"  // wav_header()
#include "pipecat/utils/errors.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

void SegmentedSTTService::discard_segment() {
  audio_buffer_.clear();
  user_speaking_ = false;
}

Awaitable<void> SegmentedSTTService::run_stt(const std::string& audio) {
  // While the user speaks the buffer keeps growing; otherwise keep about a second of audio.
  audio_buffer_ += audio;
  size_t one_second = static_cast<size_t>(sample_rate_) * 2;
  if (!user_speaking_ && audio_buffer_.size() > one_second) audio_buffer_.erase(0, audio_buffer_.size() - one_second);
  co_return;
}

Awaitable<void> SegmentedSTTService::push_frame(FramePtr frame, FrameDirection direction) {
  if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    // Once the user has spoken again, an earlier segment covers only the words before they resumed.
    t->finalized = transcribing_segment_ == segment_count_;
    transcript_pushed_ = true;
  }
  co_await STTService::push_frame(std::move(frame), direction);
}

Awaitable<void> SegmentedSTTService::process_frame(FramePtr frame, FrameDirection direction) {
  // The base forwards the VAD frame before this service transcribes anything.
  co_await STTService::process_frame(frame, direction);

  if (is<VADUserStartedSpeakingFrame>(frame)) {
    user_speaking_ = true;
    ++segment_count_;
  } else if (is<VADUserStoppedSpeakingFrame>(frame)) {
    user_speaking_ = false;
    co_await queue_buffered_segment();
  }
}

Awaitable<void> SegmentedSTTService::start(std::shared_ptr<StartFrame> frame) {
  co_await STTService::start(frame);
  if (!segment_task_) segment_task_ = create_task(segment_task_handler(), "segment_transcription");
}

Awaitable<void> SegmentedSTTService::stop(std::shared_ptr<EndFrame> frame) {
  // Transcribe what is queued before the service stops.
  if (segment_task_) {
    segment_queue_.put_nowait(std::nullopt);
    co_await segment_task_done_.wait();
    segment_task_ = nullptr;
  }
  co_await STTService::stop(frame);
}

Awaitable<void> SegmentedSTTService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await cancel_segment_task();
  co_await STTService::cancel(frame);
}

Awaitable<void> SegmentedSTTService::cleanup() {
  co_await cancel_segment_task();
  co_await STTService::cleanup();
}

Awaitable<void> SegmentedSTTService::cancel_segment_task() {
  if (segment_task_) co_await cancel_task(std::exchange(segment_task_, nullptr));
  segment_queue_.clear();
}

Awaitable<void> SegmentedSTTService::queue_buffered_segment() {
  std::string pcm = std::move(audio_buffer_);
  audio_buffer_.clear();
  // Nothing to transcribe, or a service that can no longer work: no transcript will follow.
  if (pcm.empty() || !is_usable()) {
    co_await cancel_ttfb_timeout();
    co_return;
  }

  // A segment ends right where the VAD stopped, and models tend to drop or garble the last word then.
  size_t silence = static_cast<size_t>(std::max(0.0, sample_rate_ * trailing_silence_secs_)) * 2;
  pcm.append(silence, '\0');
  int rate = segment_sample_rate();
  if (rate > 0 && rate != sample_rate_) pcm = resample_audio(pcm, sample_rate_, rate);
  std::string segment = wants_wav_segments() ? wav_header(pcm.size(), rate, 1) + pcm : std::move(pcm);
  segment_queue_.put_nowait(Segment{std::move(segment), segment_count_});
}

Awaitable<void> SegmentedSTTService::segment_task_handler() {
  while (true) {
    auto segment = co_await segment_queue_.get();
    if (!segment) break;
    co_await transcribe(std::move(*segment));
  }
  segment_task_done_.set();
}

Awaitable<void> SegmentedSTTService::transcribe(Segment segment) {
  transcribing_segment_ = segment.number;
  transcript_pushed_ = false;
  std::exception_ptr error;
  try {
    co_await run_segment(std::move(segment.audio));
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await cancel_ttfb_timeout();  // no transcript will follow
    co_await push_error("STT error: " + exception_message(error), error);
  } else if (!transcript_pushed_) {
    co_await cancel_ttfb_timeout();  // e.g. the provider heard nothing
  }
}

}  // namespace pipecat
