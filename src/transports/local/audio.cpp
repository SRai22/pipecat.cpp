#ifdef PIPECAT_WITH_MINIAUDIO

#include "pipecat/transports/local/audio.hpp"

#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

void check(ma_result result, const char* what) {
  if (result != MA_SUCCESS) throw std::runtime_error(std::string(what) + ": " + ma_result_description(result));
}

/// Owns a miniaudio context for the lifetime of a device or a listing.
struct Context {
  ma_context ctx;
  ma_device_info* playback = nullptr;
  ma_device_info* capture = nullptr;
  ma_uint32 playback_count = 0;
  ma_uint32 capture_count = 0;

  Context() {
    check(ma_context_init(nullptr, 0, nullptr, &ctx), "audio context");
    check(ma_context_get_devices(&ctx, &playback, &playback_count, &capture, &capture_count), "audio devices");
  }
  ~Context() { ma_context_uninit(&ctx); }
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
};

}  // namespace

std::vector<std::string> list_audio_devices(bool capture) {
  Context c;
  std::vector<std::string> names;
  auto* infos = capture ? c.capture : c.playback;
  for (ma_uint32 i = 0; i < (capture ? c.capture_count : c.playback_count); ++i) names.emplace_back(infos[i].name);
  return names;
}

/// Opens a device on `Context` and keeps both alive together.
struct DeviceBase {
  // The context lives on the heap: the device refers to it for its whole life.
  std::unique_ptr<Context> context = std::make_unique<Context>();
  ma_device device;
  bool initialized = false;
  bool started = false;

  ~DeviceBase() { close(); }

  void open(ma_device_type type, int rate, int channels, std::optional<int> index, ma_device_data_proc callback,
            void* user_data) {
    auto cfg = ma_device_config_init(type);
    const bool capture = type == ma_device_type_capture;
    // Only the side matching `type` is used by miniaudio.
    cfg.capture.format = cfg.playback.format = ma_format_s16;
    cfg.capture.channels = cfg.playback.channels = static_cast<ma_uint32>(channels);
    if (index) {
      auto count = capture ? context->capture_count : context->playback_count;
      if (*index < 0 || static_cast<ma_uint32>(*index) >= count) throw std::out_of_range("audio device index");
      auto* id = &(capture ? context->capture : context->playback)[*index].id;
      (capture ? cfg.capture.pDeviceID : cfg.playback.pDeviceID) = id;
    }
    cfg.sampleRate = static_cast<ma_uint32>(rate);
    cfg.dataCallback = callback;
    cfg.pUserData = user_data;
    check(ma_device_init(&context->ctx, &cfg, &device), "audio device");
    initialized = true;
  }

  void start() {
    if (initialized && !started) {
      check(ma_device_start(&device), "start audio device");
      started = true;
    }
  }

  void close() {
    if (initialized) ma_device_uninit(&device);
    initialized = started = false;
  }
};

//
// Input
//

struct LocalAudioInputTransport::Device : DeviceBase {
  LocalAudioInputTransport* owner = nullptr;
};

LocalAudioInputTransport::LocalAudioInputTransport(LocalAudioTransportParams params)
    : BaseInputTransport(params, {}, "LocalAudioInputTransport"), local_params_(std::move(params)) {}

LocalAudioInputTransport::~LocalAudioInputTransport() = default;

Awaitable<void> LocalAudioInputTransport::setup(const FrameProcessorSetup& setup) {
  co_await BaseInputTransport::setup(setup);
  executor_ = co_await asio::this_coro::executor;
  if (!local_params_.audio_in_enabled) co_return;
  device_ = std::make_unique<Device>();
  device_->owner = this;
  device_->open(
      ma_device_type_capture, sample_rate(), local_params_.audio_in_channels, local_params_.input_device_index,
      [](ma_device* d, void*, const void* input, ma_uint32 frames) {
        // Runs on the audio thread: hand the samples to the loop thread.
        auto* self = static_cast<Device*>(d->pUserData)->owner;
        std::string audio(static_cast<const char*>(input), frames * ma_get_bytes_per_frame(d->capture.format, d->capture.channels));
        asio::co_spawn(
            self->executor_,
            self->push_audio_frame(std::make_shared<InputAudioRawFrame>(std::move(audio), self->sample_rate(),
                                                                         self->local_params_.audio_in_channels)),
            asio::detached);
      },
      device_.get());
}

Awaitable<void> LocalAudioInputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseInputTransport::start(frame);
  if (device_) device_->start();
  co_await set_transport_ready(frame);
}

Awaitable<void> LocalAudioInputTransport::stop(std::shared_ptr<EndFrame> frame) {
  if (device_) device_->close();
  co_await BaseInputTransport::stop(frame);
}

Awaitable<void> LocalAudioInputTransport::cancel(std::shared_ptr<CancelFrame> frame) {
  if (device_) device_->close();
  co_await BaseInputTransport::cancel(frame);
}

Awaitable<void> LocalAudioInputTransport::cleanup() {
  if (device_) device_->close();
  co_await BaseInputTransport::cleanup();
}

//
// Output
//

struct LocalAudioOutputTransport::Device : DeviceBase {
  std::mutex mutex;
  std::deque<char> buffer;
  size_t bytes_per_frame = 2;
};

LocalAudioOutputTransport::LocalAudioOutputTransport(LocalAudioTransportParams params)
    : BaseOutputTransport(params, {}, "LocalAudioOutputTransport"), local_params_(std::move(params)) {}

LocalAudioOutputTransport::~LocalAudioOutputTransport() = default;

Awaitable<void> LocalAudioOutputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseOutputTransport::start(frame);
  if (local_params_.audio_out_enabled && !device_) {
    device_ = std::make_unique<Device>();
    device_->bytes_per_frame = 2 * static_cast<size_t>(local_params_.audio_out_channels);
    device_->open(
        ma_device_type_playback, sample_rate(), local_params_.audio_out_channels, local_params_.output_device_index,
        [](ma_device* d, void* output, const void*, ma_uint32 frames) {
          auto* dev = static_cast<Device*>(d->pUserData);
          size_t wanted = frames * dev->bytes_per_frame;
          auto* out = static_cast<char*>(output);
          std::lock_guard lock(dev->mutex);
          size_t n = std::min(wanted, dev->buffer.size());
          std::copy_n(dev->buffer.begin(), n, out);
          dev->buffer.erase(dev->buffer.begin(), dev->buffer.begin() + n);
          std::memset(out + n, 0, wanted - n);  // Underrun plays silence.
        },
        device_.get());
    device_->start();
  }
  co_await set_transport_ready(frame);
}

Awaitable<void> LocalAudioOutputTransport::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseOutputTransport::stop(frame);
  if (device_) device_->close();
}

Awaitable<void> LocalAudioOutputTransport::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseOutputTransport::cancel(frame);
  if (device_) device_->close();
}

Awaitable<void> LocalAudioOutputTransport::cleanup() {
  co_await BaseOutputTransport::cleanup();
  if (device_) device_->close();
}

Awaitable<void> LocalAudioOutputTransport::process_frame(FramePtr frame, FrameDirection direction) {
  co_await BaseOutputTransport::process_frame(frame, direction);
  if (is<InterruptionFrame>(frame) && device_) {
    std::lock_guard lock(device_->mutex);
    device_->buffer.clear();
  }
}

Awaitable<bool> LocalAudioOutputTransport::write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  if (!device_) co_return false;
  size_t buffered;
  {
    std::lock_guard lock(device_->mutex);
    device_->buffer.insert(device_->buffer.end(), frame->audio.begin(), frame->audio.end());
    buffered = device_->buffer.size();
  }
  // Wait until the device has played down to one chunk, which paces the caller.
  auto chunk = static_cast<size_t>(audio_chunk_size());
  while (buffered > chunk) {
    co_await sleep(Seconds(0.005));
    std::lock_guard lock(device_->mutex);
    buffered = device_->buffer.size();
  }
  co_return true;
}

LocalAudioTransport::LocalAudioTransport(LocalAudioTransportParams params)
    : BaseTransport(default_object_name("LocalAudioTransport")),
      input_(std::make_shared<LocalAudioInputTransport>(params)),
      output_(std::make_shared<LocalAudioOutputTransport>(params)) {}

}  // namespace pipecat

#endif  // PIPECAT_WITH_MINIAUDIO
