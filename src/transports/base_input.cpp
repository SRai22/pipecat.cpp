#include "pipecat/transports/base_input.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

BaseInputTransport::BaseInputTransport(TransportParams params, Options options, const char* type_name)
    : FrameProcessor(std::move(options), type_name), params_(std::move(params)) {}

Awaitable<void> BaseInputTransport::setup(const FrameProcessorSetup& setup) {
  co_await FrameProcessor::setup(setup);
  sample_rate_ = params_.audio_in_sample_rate.value_or(setup.audio_in_sample_rate);
  if (params_.audio_in_filter) co_await params_.audio_in_filter->start(sample_rate_);
}

Awaitable<void> BaseInputTransport::cleanup() {
  co_await FrameProcessor::cleanup();
  co_await cancel_audio_task();
  if (params_.audio_in_filter) co_await params_.audio_in_filter->stop();
}

Awaitable<void> BaseInputTransport::start(std::shared_ptr<StartFrame>) {
  paused_ = false;
  co_return;
}

Awaitable<void> BaseInputTransport::stop(std::shared_ptr<EndFrame>) { co_await cancel_audio_task(); }

Awaitable<void> BaseInputTransport::pause(std::shared_ptr<StopFrame>) {
  paused_ = true;
  co_await cancel_audio_task();
  create_audio_task();
}

Awaitable<void> BaseInputTransport::cancel(std::shared_ptr<CancelFrame>) { co_await cancel_audio_task(); }

Awaitable<void> BaseInputTransport::set_transport_ready(std::shared_ptr<StartFrame>) {
  create_audio_task();
  co_return;
}

Awaitable<void> BaseInputTransport::push_audio_frame(std::shared_ptr<InputAudioRawFrame> frame) {
  if (params_.audio_in_enabled && !paused_) audio_in_queue_.put_nowait(std::move(frame));
  co_return;
}

Awaitable<void> BaseInputTransport::push_video_frame(std::shared_ptr<InputImageRawFrame> frame) {
  if (params_.video_in_enabled && !paused_) co_await push_frame(frame);
}

Awaitable<void> BaseInputTransport::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  if (auto s = frame_ptr_cast<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await start(s);
  } else if (auto c = frame_ptr_cast<CancelFrame>(frame)) {
    co_await cancel(c);
    co_await push_frame(frame, direction);
  } else if (auto a = frame_ptr_cast<InputAudioRawFrame>(frame)) {
    co_await push_audio_frame(a);
  } else if (is<SystemFrame>(frame)) {
    co_await push_frame(frame, direction);
  } else if (is<InputTransportStartAudioStreamingFrame>(frame)) {
    co_await start_audio_in_streaming();
  } else if (auto e = frame_ptr_cast<EndFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await stop(e);
  } else if (auto st = frame_ptr_cast<StopFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await pause(st);
  } else if (is<FilterControlFrame>(frame) && params_.audio_in_filter) {
    co_await params_.audio_in_filter->process_frame(frame);
  } else {
    co_await push_frame(frame, direction);
  }
}

void BaseInputTransport::create_audio_task() {
  if (!audio_task_ && params_.audio_in_enabled) audio_task_ = create_task(audio_task_handler(), "audio_in");
}

Awaitable<void> BaseInputTransport::cancel_audio_task() {
  if (audio_task_) co_await cancel_task(std::exchange(audio_task_, nullptr));
}

Awaitable<void> BaseInputTransport::audio_task_handler() {
  while (true) {
    auto frame = co_await audio_in_queue_.get();
    if (params_.audio_in_filter) frame->audio = co_await params_.audio_in_filter->filter(std::move(frame->audio));
    if (frame->audio.empty()) continue;
    if (params_.audio_in_passthrough) co_await push_frame(frame);
  }
}

}  // namespace pipecat
