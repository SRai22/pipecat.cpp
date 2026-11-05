#include "pipecat/services/segmented_stt_service.hpp"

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
    t->finalized = true;
    transcript_pushed_ = true;
  }
  co_await STTService::push_frame(std::move(frame), direction);
}

Awaitable<void> SegmentedSTTService::process_frame(FramePtr frame, FrameDirection direction) {
  // The base forwards the VAD frame before this service transcribes anything.
  co_await STTService::process_frame(frame, direction);

  if (is<VADUserStartedSpeakingFrame>(frame)) {
    user_speaking_ = true;
  } else if (is<VADUserStoppedSpeakingFrame>(frame)) {
    user_speaking_ = false;
    co_await transcribe_buffered_segment();
  }
}

Awaitable<void> SegmentedSTTService::transcribe_buffered_segment() {
  std::string pcm = std::move(audio_buffer_);
  audio_buffer_.clear();
  if (pcm.empty()) {
    co_await cancel_ttfb_timeout();  // no transcript will follow
    co_return;
  }

  std::string segment = wants_wav_segments() ? wav_header(pcm.size(), sample_rate_, 1) + pcm : std::move(pcm);

  transcript_pushed_ = false;
  std::exception_ptr error;
  try {
    co_await run_segment(std::move(segment));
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
