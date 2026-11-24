// Base class for STT services that transcribe one VAD-delimited speech segment at a time.
#pragma once

#include <optional>
#include <string>

#include "pipecat/audio/speech_segment_buffer.hpp"
#include "pipecat/services/stt_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Transcribes speech in segments delimited by VAD, instead of streaming every audio frame.
///
/// Needs a VAD ahead of it in the pipeline (a `VADProcessor`) so `VADUserStartedSpeakingFrame` and
/// `VADUserStoppedSpeakingFrame` reach it. Input audio is buffered: it grows while the user is
/// speaking, and while not speaking only the last second is kept, to cover the delay between the
/// start of speech and the VAD noticing it.
///
/// On `VADUserStoppedSpeakingFrame` the stop frame is forwarded first. The buffered segment, padded
/// with `trailing_silence_secs` of silence so the model hears the end of the last word (a WAV
/// container by default, raw 16-bit PCM when `wants_wav_segments()` is false, resampled to
/// `segment_sample_rate()`), is queued. One background task hands queued segments to `run_segment()`
/// in order, so audio and other frames keep flowing meanwhile, and the transcript may arrive after a
/// downstream user aggregator has already closed the turn. A graceful stop transcribes what is
/// queued first; a cancel drops it. Subclasses push the result with `push_transcription()`.
///
/// A `TranscriptionFrame` is marked `finalized` only when no newer speech segment has started: once
/// the user speaks again it covers only the words before they resumed.
///
/// An empty segment (nothing buffered, e.g. after `discard_segment()`) is not transcribed.
/// Python's `SegmentedSTTService` (v1.7.0) would upload an empty file.
class SegmentedSTTService : public STTService {
 public:
  using STTService::STTService;

  /// Drops the audio buffered so far and forgets that an utterance is in progress. A stage change
  /// that lands mid-utterance (a gate that swallowed the VAD start) calls this so the stop that
  /// follows does not transcribe stale audio.
  void discard_segment();

  /// The most seconds of speech a segment keeps (its last ones); unlimited by default. Bounds the memory and
  /// the request size of a very long utterance.
  void set_max_segment_secs(std::optional<double> secs) { segment_buffer_.set_max_secs(secs); }

  /// Seconds of silence appended to each segment before it is transcribed (0 disables).
  void set_trailing_silence_secs(double secs) { trailing_silence_secs_ = secs; }

  /// The rate of the segments handed to `run_segment()`. Defaults to the service's input rate;
  /// a local model that reads one fixed rate overrides it.
  virtual int segment_sample_rate() const { return sample_rate_; }

  /// Whether segments reach `run_segment()` as a WAV container (the default) or as raw PCM.
  virtual bool wants_wav_segments() const { return true; }

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;

  /// Buffers the audio frame (the counterpart of Python's `process_audio_frame`).
  Awaitable<void> run_stt(const std::string& audio) final;

  /// Transcribes one segment and pushes the transcript with `push_transcription()`.
  virtual Awaitable<void> run_segment(std::string audio) = 0;

 protected:
  SpeechSegmentBuffer segment_buffer_;
  bool user_speaking_ = false;

 private:
  struct Segment {
    std::string audio;
    int number = 0;
  };

  Awaitable<void> queue_buffered_segment();
  Awaitable<void> segment_task_handler();
  Awaitable<void> transcribe(Segment segment);
  Awaitable<void> cancel_segment_task();

  double trailing_silence_secs_ = 0.5;
  bool transcript_pushed_ = false;  ///< A TranscriptionFrame went out during the current segment.
  int segment_count_ = 0;           ///< Speech segments started so far.
  int transcribing_segment_ = 0;    ///< The number of the segment being transcribed.
  Queue<std::optional<Segment>> segment_queue_;  ///< nullopt tells the task to finish.
  Task segment_task_;
  Event segment_task_done_;
};

}  // namespace pipecat
