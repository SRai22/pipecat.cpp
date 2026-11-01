// Transports: the processors that connect a pipeline to the outside world.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/processors/frame_processor.hpp"

namespace pipecat {

/// Filters audio (noise suppression...). Implementations process 16-bit PCM.
class BaseAudioFilter {
 public:
  virtual ~BaseAudioFilter() = default;
  virtual Awaitable<void> start(int sample_rate) { co_return; }
  virtual Awaitable<void> stop() { co_return; }
  virtual Awaitable<void> process_frame(const FramePtr& frame) { co_return; }
  virtual Awaitable<std::string> filter(std::string audio) = 0;
};

struct TransportParams {
  bool audio_out_enabled = false;
  std::optional<int> audio_out_sample_rate;
  int audio_out_channels = 1;
  /// Chunks written to the transport are 10ms x this.
  int audio_out_10ms_chunks = 4;
  std::shared_ptr<BaseAudioFilter> audio_out_filter;
  double audio_out_volume = 1.0;
  int audio_out_end_silence_secs = 2;
  double audio_out_write_timeout_secs = 10.0;

  bool audio_in_enabled = false;
  std::optional<int> audio_in_sample_rate;
  int audio_in_channels = 1;
  std::shared_ptr<BaseAudioFilter> audio_in_filter;
  bool audio_in_stream_on_start = true;
  bool audio_in_passthrough = true;

  bool video_in_enabled = false;
  bool video_out_enabled = false;
  bool video_out_is_live = false;
  int video_out_width = 1024;
  int video_out_height = 768;
  int video_out_framerate = 30;
};

class BaseInputTransport;
class BaseOutputTransport;

/// A transport has an input processor (first in the pipeline) and an output
/// processor (last before the assistant aggregator).
class BaseTransport : public BaseObject {
 public:
  explicit BaseTransport(std::string name) : BaseObject(std::move(name)) {}
  virtual std::shared_ptr<BaseInputTransport> input() = 0;
  virtual std::shared_ptr<BaseOutputTransport> output() = 0;
};

}  // namespace pipecat
