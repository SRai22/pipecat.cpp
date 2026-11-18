// Transports: the processors that connect a pipeline to the outside world.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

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
  /// Send silence while nothing is queued (a transport with its own clock, like WebRTC, keeps time that way).
  bool audio_out_auto_silence = true;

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
///
/// Writing a transport (to bring your own audio or WebRTC stack): derive an input from
/// `BaseInputTransport` and an output from `BaseOutputTransport`, and put `input()` first and
/// `output()` after the processors that produce audio. The pipeline needs these from them.
///
/// Input:
/// - Audio: `push_audio_frame()` with 16-bit mono PCM `InputAudioRawFrame`s, at the pipeline's
///   `audio_in_sample_rate` (16 kHz unless `PipelineParams` says otherwise). Set
///   `TransportParams::audio_in_enabled`. `audio_in_filter` is applied to each chunk.
/// - Client messages (RTVI and your own): `broadcast_frame_instance()` an `InputTransportMessageFrame`
///   carrying the JSON. It goes both ways on purpose: a worker's `enable_rtvi` puts the `RTVIProcessor`
///   ahead of the transport, so only the upstream copy reaches it, and it turns RTVI messages into
///   `RTVIClientMessageFrame`s (and answers `client-ready` with `bot-ready`).
/// - Call `set_transport_ready()` from `start()` once the transport can receive.
///
/// Output:
/// - Audio: `write_audio_frame()` gets `OutputAudioRawFrame`s resampled to the transport's rate (24 kHz
///   unless `PipelineParams` says otherwise), in chunks of `audio_out_10ms_chunks` x 10 ms. It should
///   take about as long as the audio lasts, since that paces playback. Set
///   `TransportParams::audio_out_enabled`; `audio_out_end_silence_secs` (default 2) writes silence at
///   the end of a session. `BaseOutputTransport` reports `BotStartedSpeakingFrame` /
///   `BotStoppedSpeakingFrame` from the audio it plays and drops queued audio on an interruption.
/// - Messages to the client: `send_message()` gets `OutputTransportMessageFrame`s (in order with the
///   audio) and `OutputTransportMessageUrgentFrame`s (at once). RTVI messages arrive as the latter.
///
/// Connection events (by convention, as `WebsocketServerTransport` does): `on_client_connected` and
/// `on_client_disconnected`, so a bot can end its session when the client goes.
class BaseTransport : public BaseObject {
 public:
  explicit BaseTransport(std::string name) : BaseObject(std::move(name)) {}
  virtual std::shared_ptr<BaseInputTransport> input() = 0;
  virtual std::shared_ptr<BaseOutputTransport> output() = 0;
};

}  // namespace pipecat
