#include "pipecat/transports/websocket/connection.hpp"

#include <cstring>

#include "pipecat/clocks/clocks.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
double now_secs() { return monotonic_ns() / 1e9; }
}  // namespace

std::string wav_header(size_t data_size, int sample_rate, int channels) {
  std::string h(44, '\0');
  auto put32 = [&](size_t off, uint32_t v) { std::memcpy(h.data() + off, &v, 4); };
  auto put16 = [&](size_t off, uint16_t v) { std::memcpy(h.data() + off, &v, 2); };
  std::memcpy(h.data(), "RIFF", 4);
  put32(4, static_cast<uint32_t>(36 + data_size));
  std::memcpy(h.data() + 8, "WAVEfmt ", 8);
  put32(16, 16);
  put16(20, 1);
  put16(22, static_cast<uint16_t>(channels));
  put32(24, static_cast<uint32_t>(sample_rate));
  put32(28, static_cast<uint32_t>(sample_rate * channels * 2));
  put16(32, static_cast<uint16_t>(channels * 2));
  put16(34, 16);
  std::memcpy(h.data() + 36, "data", 4);
  put32(40, static_cast<uint32_t>(data_size));
  return h;
}

//
// Input
//

WebsocketConnectionInput::WebsocketConnectionInput(WebsocketConnectionTransport& transport,
                                                   WebsocketServerParams params, std::shared_ptr<WebsocketLink> link)
    : BaseInputTransport(params, {}, "WebsocketConnectionInput"),
      transport_(transport),
      ws_params_(std::move(params)),
      link_(std::move(link)) {}

Awaitable<void> WebsocketConnectionInput::setup(const FrameProcessorSetup& setup) {
  co_await BaseInputTransport::setup(setup);
  if (ws_params_.serializer) co_await ws_params_.serializer->setup(setup);
}

Awaitable<void> WebsocketConnectionInput::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseInputTransport::start(frame);
  co_await transport_.connect();
  co_await transport_.fire(transport_.connected_event());
  if (!receive_task_) receive_task_ = create_task(receive_loop(), "websocket_receive");
  if (ws_params_.session_timeout && !timeout_task_) timeout_task_ = create_task(session_timer(), "session_timeout");
  co_await set_transport_ready(frame);
}

Awaitable<void> WebsocketConnectionInput::stop_receiving() {
  if (timeout_task_) co_await cancel_task(std::exchange(timeout_task_, nullptr));
  if (receive_task_) co_await cancel_task(std::exchange(receive_task_, nullptr));
}

Awaitable<void> WebsocketConnectionInput::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseInputTransport::stop(frame);
  co_await stop_receiving();
}

Awaitable<void> WebsocketConnectionInput::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseInputTransport::cancel(frame);
  co_await stop_receiving();
}

Awaitable<void> WebsocketConnectionInput::cleanup() {
  co_await BaseInputTransport::cleanup();
  co_await stop_receiving();
}

Awaitable<void> WebsocketConnectionInput::receive_loop() {
  while (true) {
    WebsocketMessage message;
    std::exception_ptr error;
    try {
      message = co_await link_->connection->receive();
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      if (is_cancellation(error)) std::rethrow_exception(error);
      break;  // Closed by the peer.
    }
    if (!ws_params_.serializer) continue;
    auto frame = co_await ws_params_.serializer->deserialize(SerializedFrame{message.binary, std::move(message.data)});
    if (!frame) continue;
    if (auto audio = frame_ptr_cast<InputAudioRawFrame>(frame)) {
      co_await push_audio_frame(audio);
    } else {
      // Client messages go both ways, so an RTVIProcessor ahead of the transport (the worker's
      // enable_rtvi puts it first) receives them too.
      if (is<InputTransportMessageFrame>(frame)) {
        co_await broadcast_frame_instance(frame);
      } else {
        co_await push_frame(frame);
      }
    }
  }
  co_await transport_.fire(transport_.disconnected_event());
}

Awaitable<void> WebsocketConnectionInput::session_timer() {
  co_await sleep(Seconds(*ws_params_.session_timeout));
  co_await transport_.fire("on_session_timeout");
}

//
// Output
//

WebsocketConnectionOutput::WebsocketConnectionOutput(WebsocketServerParams params, std::shared_ptr<WebsocketLink> link)
    : BaseOutputTransport(params, {}, "WebsocketConnectionOutput"),
      ws_params_(std::move(params)),
      link_(std::move(link)) {}

Awaitable<void> WebsocketConnectionOutput::setup(const FrameProcessorSetup& setup) {
  co_await BaseOutputTransport::setup(setup);
  send_interval_ = static_cast<double>(audio_chunk_size()) / sample_rate() / 2.0 / params_.audio_out_channels;
}

Awaitable<void> WebsocketConnectionOutput::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseOutputTransport::start(frame);
  co_await set_transport_ready(frame);
}

Awaitable<void> WebsocketConnectionOutput::close_connection() {
  if (!link_->connected()) co_return;
  std::exception_ptr error;
  try {
    co_await link_->connection->close();
  } catch (...) {
    error = std::current_exception();
  }
  if (error && is_cancellation(error)) std::rethrow_exception(error);
}

Awaitable<void> WebsocketConnectionOutput::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseOutputTransport::stop(frame);
  co_await write_frame(frame);
  co_await close_connection();
}

Awaitable<void> WebsocketConnectionOutput::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseOutputTransport::cancel(frame);
  co_await write_frame(frame);
  co_await close_connection();
}

Awaitable<void> WebsocketConnectionOutput::cleanup() {
  co_await BaseOutputTransport::cleanup();
  co_await close_connection();
}

Awaitable<void> WebsocketConnectionOutput::process_frame(FramePtr frame, FrameDirection direction) {
  co_await BaseOutputTransport::process_frame(frame, direction);
  if (is<InterruptionFrame>(frame)) {
    co_await write_frame(frame);
    next_send_time_ = 0;
  }
}

Awaitable<bool> WebsocketConnectionOutput::write_frame(FramePtr frame) {
  if (!ws_params_.serializer || !link_->connected()) co_return false;
  auto data = co_await ws_params_.serializer->serialize(frame);
  if (!data) co_return true;
  std::exception_ptr error;
  try {
    if (data->binary) {
      co_await link_->connection->send_binary(std::move(data->data));
    } else {
      co_await link_->connection->send_text(std::move(data->data));
    }
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    logger::warning("{}: send failed: {}", name(), exception_message(error));
    co_return false;
  }
  co_return true;
}

Awaitable<void> WebsocketConnectionOutput::send_message(FramePtr frame) { co_await write_frame(frame); }

Awaitable<bool> WebsocketConnectionOutput::write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  if (!link_->connected()) {
    // Keep the playback clock going so the pipeline keeps its pace.
    co_await write_audio_sleep();
    co_return false;
  }
  auto out = std::make_shared<OutputAudioRawFrame>(frame->audio, sample_rate(), params_.audio_out_channels);
  if (ws_params_.add_wav_header)
    out->audio = wav_header(out->audio.size(), sample_rate(), params_.audio_out_channels) + out->audio;
  if (!co_await write_frame(out)) co_return false;
  co_await write_audio_sleep();
  co_return true;
}

Awaitable<void> WebsocketConnectionOutput::write_audio_sleep() {
  // Simulate the playback clock of a real device.
  double now = now_secs();
  double sleep_duration = std::max(0.0, next_send_time_ - now);
  if (sleep_duration > 0) co_await sleep(Seconds(sleep_duration));
  if (sleep_duration == 0) {
    next_send_time_ = now_secs() + send_interval_;
  } else {
    next_send_time_ += send_interval_;
  }
}

//
// Transports
//

WebsocketConnectionTransport::WebsocketConnectionTransport(WebsocketServerParams params, ConnectFn connect,
                                                           const char* type_name, std::string connected_event,
                                                           std::string disconnected_event)
    : BaseTransport(default_object_name(type_name)),
      connect_(std::move(connect)),
      connected_event_(std::move(connected_event)),
      disconnected_event_(std::move(disconnected_event)),
      link_(std::make_shared<WebsocketLink>()),
      input_(std::make_shared<WebsocketConnectionInput>(*this, params, link_)),
      output_(std::make_shared<WebsocketConnectionOutput>(params, link_)) {
  register_event_handler(connected_event_);
  register_event_handler(disconnected_event_);
  register_event_handler("on_session_timeout");
}

Awaitable<void> WebsocketConnectionTransport::connect() {
  if (!link_->connected()) link_->connection = co_await connect_();
}

Awaitable<void> WebsocketConnectionTransport::fire(const std::string& event) { co_await call_event_handler(event); }

WebsocketClientTransport::WebsocketClientTransport(WebsocketServerParams params, std::string url, Headers headers)
    : WebsocketConnectionTransport(
          std::move(params),
          [url = std::move(url), headers = std::move(headers)]() { return WebsocketClient::connect(url, headers); },
          "WebsocketClientTransport", "on_connected", "on_disconnected") {}

WebsocketSessionTransport::WebsocketSessionTransport(WebsocketServerParams params,
                                                     std::unique_ptr<WebsocketClient> connection)
    : WebsocketConnectionTransport(
          std::move(params),
          [conn = std::make_shared<std::unique_ptr<WebsocketClient>>(std::move(connection))]()
              -> Awaitable<std::unique_ptr<WebsocketClient>> { co_return std::move(*conn); },
          "WebsocketSessionTransport", "on_client_connected", "on_client_disconnected") {}

}  // namespace pipecat
