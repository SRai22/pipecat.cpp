// The input side of a transport.
#pragma once

#include "pipecat/transports/base_transport.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr double AUDIO_INPUT_TIMEOUT_SECS = 0.5;

/// Pushes audio, video and messages received from the transport into the
/// pipeline. Subclasses call `push_audio_frame()` / `push_video_frame()` /
/// `push_frame()` as data arrives, and `set_transport_ready()` once the
/// connection is up.
class BaseInputTransport : public FrameProcessor {
 public:
  BaseInputTransport(TransportParams params, Options options, const char* type_name);

  int sample_rate() const { return sample_rate_; }
  const TransportParams& params() const { return params_; }

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;

  virtual Awaitable<void> start(std::shared_ptr<StartFrame> frame);
  virtual Awaitable<void> stop(std::shared_ptr<EndFrame> frame);
  virtual Awaitable<void> pause(std::shared_ptr<StopFrame> frame);
  virtual Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame);
  /// Starts consuming audio; call once the transport can receive.
  virtual Awaitable<void> set_transport_ready(std::shared_ptr<StartFrame> frame);

  /// Queues input audio for the pipeline.
  Awaitable<void> push_audio_frame(std::shared_ptr<InputAudioRawFrame> frame);
  Awaitable<void> push_video_frame(std::shared_ptr<InputImageRawFrame> frame);

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 protected:
  virtual Awaitable<void> start_audio_in_streaming() { co_return; }

  TransportParams params_;
  int sample_rate_ = 0;

 private:
  void create_audio_task();
  Awaitable<void> cancel_audio_task();
  Awaitable<void> audio_task_handler();

  bool paused_ = false;
  Queue<std::shared_ptr<InputAudioRawFrame>> audio_in_queue_;
  Task audio_task_;
};

}  // namespace pipecat
