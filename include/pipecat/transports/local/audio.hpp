// Local audio transport: microphone in, speakers out (miniaudio).
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/transports/base_input.hpp"
#include "pipecat/transports/base_output.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct LocalAudioTransportParams : TransportParams {
  /// Index into the capture / playback devices `list_audio_devices()` returns;
  /// the system default when unset.
  std::optional<int> input_device_index;
  std::optional<int> output_device_index;
};

/// Names of the available capture or playback devices, in index order.
std::vector<std::string> list_audio_devices(bool capture);

/// Captures microphone audio. The device runs at the pipeline's input rate;
/// miniaudio converts from the device's own format.
class LocalAudioInputTransport : public BaseInputTransport {
 public:
  explicit LocalAudioInputTransport(LocalAudioTransportParams params);
  ~LocalAudioInputTransport() override;

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> cleanup() override;

 private:
  struct Device;
  LocalAudioTransportParams local_params_;
  Executor executor_;
  std::unique_ptr<Device> device_;
};

/// Plays audio on the speakers. `write_audio_frame()` returns once the device
/// has taken most of the audio, so playback is paced by the sound card; an
/// interruption drops what is still buffered.
class LocalAudioOutputTransport : public BaseOutputTransport {
 public:
  explicit LocalAudioOutputTransport(LocalAudioTransportParams params);
  ~LocalAudioOutputTransport() override;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) override;

 private:
  struct Device;
  LocalAudioTransportParams local_params_;
  std::unique_ptr<Device> device_;
};

class LocalAudioTransport : public BaseTransport {
 public:
  explicit LocalAudioTransport(LocalAudioTransportParams params);

  std::shared_ptr<BaseInputTransport> input() override { return input_; }
  std::shared_ptr<BaseOutputTransport> output() override { return output_; }

 private:
  std::shared_ptr<LocalAudioInputTransport> input_;
  std::shared_ptr<LocalAudioOutputTransport> output_;
};

}  // namespace pipecat
