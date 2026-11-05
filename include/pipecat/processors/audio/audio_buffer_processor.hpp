// Records the conversation's audio: what the user said and what the bot played.
#pragma once

#include <optional>
#include <string>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct AudioBufferProcessorOptions {
  /// Sample rate of the recorded audio. Unset uses the pipeline's output rate.
  std::optional<int> sample_rate;
  /// 1 mixes user and bot audio into one channel; 2 puts the user on the left and the bot on the right.
  int num_channels = 1;
  /// Bytes of either track after which `on_audio_data` / `on_track_audio_data` fire and the buffers
  /// restart. 0 emits only when recording stops.
  size_t buffer_size = 0;
  /// Fire `on_user_turn_audio_data` / `on_bot_turn_audio_data` at the end of each turn.
  bool enable_turn_audio = false;
  /// Start recording with the pipeline, without a `start_recording()` call or an
  /// `AudioBufferStartRecordingFrame`.
  bool auto_start_recording = false;
  std::optional<std::string> name;
};

/// Buffers the audio of both sides of a conversation, in step with each other.
///
/// Place it after the output transport, so it sees what the bot actually played (an interrupted
/// response is cut where it was cut) as `OutputAudioRawFrame`s, and the user's microphone audio as the
/// `InputAudioRawFrame`s that pass through the pipeline. Frames pass through unchanged.
///
/// Nothing is recorded until `start_recording()` (or an `AudioBufferStartRecordingFrame`, or
/// `auto_start_recording`), so audio before that point is never kept. Both tracks are resampled to
/// `sample_rate`, kept the same length by padding the lagging one with silence, and padded with silence
/// for wall-clock gaps over 200 ms (a muted microphone, idle time between bot utterances). Recording
/// stops on `stop_recording()`, an `AudioBufferStopRecordingFrame`, an `EndFrame` or a `CancelFrame`,
/// emitting what is buffered.
///
/// Events (handlers get the arguments only; audio is 16-bit PCM):
/// - on_audio_data(std::string merged, int sample_rate, int num_channels): the merged tracks
/// - on_track_audio_data(std::string user, std::string bot, int sample_rate, int num_channels)
/// - on_user_turn_audio_data(std::string audio, int sample_rate, int num_channels): mono, at the end
///   of a user turn (with up to a second of audio from before the turn started)
/// - on_bot_turn_audio_data(std::string audio, int sample_rate, int num_channels): mono
/// - on_recording_started(), on_recording_stopped(): the latter after the final audio was emitted
class AudioBufferProcessor : public FrameProcessor {
 public:
  explicit AudioBufferProcessor(AudioBufferProcessorOptions options = {});

  int sample_rate() const { return sample_rate_; }
  int num_channels() const { return options_.num_channels; }
  bool recording() const { return recording_; }

  /// Whether either track holds audio.
  bool has_audio() const { return !user_audio_.empty() || !bot_audio_.empty(); }
  /// The two tracks as one stream: mixed for mono, user left and bot right for stereo.
  std::string merge_audio_buffers() const;

  /// Starts recording from empty buffers; does nothing when already recording.
  Awaitable<void> start_recording();
  /// Emits what is buffered, then stops; does nothing when not recording.
  Awaitable<void> stop_recording();

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  Awaitable<void> process_recording(const FramePtr& frame);
  Awaitable<void> process_turn_recording(const FramePtr& frame, const std::string& resampled);
  Awaitable<void> emit_audio_data();
  void fill_silence_gap(std::string& buffer, std::optional<double> last_update, double now, size_t frame_bytes);
  void align_tracks();
  void reset_recording();
  void reset_primary_buffers();

  AudioBufferProcessorOptions options_;
  int sample_rate_ = 0;
  size_t buffer_size_1s_ = 0;
  bool recording_ = false;
  bool user_speaking_ = false;
  bool bot_speaking_ = false;
  std::string user_audio_, bot_audio_;
  std::string user_turn_audio_, bot_turn_audio_;
  std::optional<double> last_user_update_, last_bot_update_;
  StreamResampler input_resampler_, output_resampler_;
};

}  // namespace pipecat
