// Frame serializers convert frames to and from a transport's wire format.
#pragma once

#include <optional>
#include <string>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/frames/frames.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A serialized frame: text (JSON) or binary.
struct SerializedFrame {
  bool binary = false;
  std::string data;
};

struct FrameSerializerParams {
  /// Drop RTVI protocol messages (telephony streams can't carry them).
  bool ignore_rtvi_messages = true;
  /// Sample rate of the audio received on the wire, converted to the pipeline's input rate.
  /// nullopt when the wire format carries the rate with the audio.
  std::optional<int> audio_in_sample_rate;
  /// Sample rate outgoing audio is converted to before it is encoded (same nullopt rule).
  std::optional<int> audio_out_sample_rate;
};

class FrameSerializer {
 public:
  using Params = FrameSerializerParams;

  explicit FrameSerializer(Params params = {}) : params_(params) {}
  virtual ~FrameSerializer() = default;

  /// Stores the pipeline's input rate, which incoming audio is converted to.
  virtual Awaitable<void> setup(const FrameProcessorSetup& setup) {
    sample_rate_ = setup.audio_in_sample_rate;
    co_return;
  }
  /// The wire form of `frame`, or nullopt if it isn't sent.
  virtual Awaitable<std::optional<SerializedFrame>> serialize(FramePtr frame) = 0;
  /// The frame for a message from the wire, or nullptr.
  virtual Awaitable<FramePtr> deserialize(const SerializedFrame& data) = 0;

  /// Whether `frame` is an RTVI message this serializer drops.
  bool should_ignore_frame(const FramePtr& frame) const;

  std::optional<int> audio_in_sample_rate() const { return params_.audio_in_sample_rate; }
  std::optional<int> audio_out_sample_rate() const { return params_.audio_out_sample_rate; }

 protected:
  /// Converts audio received at `audio_in_sample_rate` to the pipeline's input rate.
  std::string resample_audio_in(std::string_view audio) {
    if (!params_.audio_in_sample_rate) return std::string(audio);
    return input_resampler_.resample(audio, *params_.audio_in_sample_rate, sample_rate_);
  }
  /// Converts a frame's audio to `audio_out_sample_rate`. May return empty while the resampler
  /// holds audio for the next chunk.
  std::string resample_audio_out(const AudioRawFrame& frame) {
    if (!params_.audio_out_sample_rate) return frame.audio;
    // A stream resampler converts from one rate, so audio at another rate starts a new one.
    if (output_rate_ && frame.sample_rate != output_rate_) output_resampler_.reset();
    output_rate_ = frame.sample_rate;
    return output_resampler_.resample(frame.audio, frame.sample_rate, *params_.audio_out_sample_rate);
  }
  /// Discards outgoing audio still in the resampler, such as after an interruption.
  void reset_audio_out() { output_resampler_.reset(); }

  Params params_;
  /// The pipeline's input rate, set in setup().
  int sample_rate_ = 0;

 private:
  StreamResampler input_resampler_;
  StreamResampler output_resampler_;
  int output_rate_ = 0;
};

}  // namespace pipecat
