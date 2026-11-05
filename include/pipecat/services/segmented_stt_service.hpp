// Base class for STT services that transcribe one VAD-delimited speech segment at a time.
#pragma once

#include <string>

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
/// On `VADUserStoppedSpeakingFrame` the stop frame is forwarded first, then the buffered segment
/// (a WAV container by default, raw 16-bit PCM when `wants_wav_segments()` is false) is handed to
/// `run_segment()` **inline**, so the transcript is pushed after the stop frame and may arrive after
/// a downstream user aggregator has already closed the turn. Subclasses push the result with
/// `push_transcription()`. Every `TranscriptionFrame` is marked `finalized`, since a segment yields
/// one final transcript.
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

  /// Whether segments reach `run_segment()` as a WAV container (the default) or as raw PCM.
  virtual bool wants_wav_segments() const { return true; }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;

  /// Buffers the audio frame (the counterpart of Python's `process_audio_frame`).
  Awaitable<void> run_stt(const std::string& audio) final;

  /// Transcribes one segment and pushes the transcript with `push_transcription()`.
  virtual Awaitable<void> run_segment(std::string audio) = 0;

 protected:
  std::string audio_buffer_;
  bool user_speaking_ = false;

 private:
  Awaitable<void> transcribe_buffered_segment();

  bool transcript_pushed_ = false;  ///< A TranscriptionFrame went out during the current segment.
};

}  // namespace pipecat
