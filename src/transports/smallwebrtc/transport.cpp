#ifdef PIPECAT_WITH_WEBRTC

#include "pipecat/transports/smallwebrtc/transport.hpp"

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

/// What both processors share: the connection, its state, and the translation of its events.
class SmallWebRTCClient : public std::enable_shared_from_this<SmallWebRTCClient> {
 public:
  explicit SmallWebRTCClient(std::shared_ptr<SmallWebRTCConnection> connection) : connection_(std::move(connection)) {}

  SmallWebRTCTransport* transport = nullptr;
  SmallWebRTCInputTransport* input = nullptr;

  const std::shared_ptr<SmallWebRTCConnection>& connection() const { return connection_; }

  /// Hooks the connection's events up. Not in the constructor: it needs a shared_ptr to this.
  void init() {
    auto weak = weak_from_this();
    connection_->add_event_handler("connected", [weak]() -> Awaitable<void> {
      if (auto self = weak.lock()) co_await self->handle_client_connected();
    });
    connection_->add_event_handler("disconnected", [weak]() -> Awaitable<void> {
      if (auto self = weak.lock()) self->handle_peer_disconnected();
      co_return;
    });
    connection_->add_event_handler("closed", [weak]() -> Awaitable<void> {
      if (auto self = weak.lock()) co_await self->handle_client_closed();
    });
    connection_->add_event_handler("app-message", [weak](json::value message) -> Awaitable<void> {
      if (auto self = weak.lock()) co_await self->handle_app_message(std::move(message));
    });
  }

  Awaitable<void> setup(const TransportParams& params, const FrameProcessorSetup& setup) {
    executor_ = co_await asio::this_coro::executor;
    params_ = params;
    in_rate_ = params.audio_in_sample_rate.value_or(setup.audio_in_sample_rate);
    out_rate_ = params.audio_out_sample_rate.value_or(setup.audio_out_sample_rate);
    if (params.audio_out_enabled && params.audio_out_channels != 1) {
      throw std::invalid_argument("SmallWebRTCTransport sends mono audio: set audio_out_channels to 1");
    }
    if (params.video_in_enabled || params.video_out_enabled) {
      logger::warning("SmallWebRTCTransport does not support video yet; video_in/out_enabled is ignored");
    }
  }

  void start_audio_input() {
    if (!params_ || !params_->audio_in_enabled || !input) return;
    // Called on the loop thread, so the frames go straight into the input's queue.
    connection_->set_audio_input(in_rate_, params_->audio_in_channels,
                                 [ex = executor_, in = input](std::shared_ptr<InputAudioRawFrame> frame) {
                                   asio::co_spawn(ex, in->push_audio_frame(std::move(frame)), asio::detached);
                                 });
  }

  void stop_audio_input() {
    if (params_ && params_->audio_in_enabled) connection_->set_audio_input(in_rate_, params_->audio_in_channels, nullptr);
  }

  Awaitable<void> connect() {
    // The connection may already be up (the client joined before the pipeline was ready).
    if (connection_->is_connected()) co_return;
    logger::info("Connecting to Small WebRTC");
    co_await connection_->connect();
  }

  Awaitable<void> disconnect() {
    if (!connection_->is_connected() || closing_) co_return;
    logger::info("Disconnecting from Small WebRTC");
    closing_ = true;
    co_await connection_->disconnect();
    handle_peer_disconnected();
  }

  Awaitable<void> send_message(const json::value& message) {
    if (closing_) {
      logger::debug("Discarding app message: peer connection is closing.");
      co_return;
    }
    connection_->send_app_message(message);
  }

  Awaitable<bool> write_audio(const std::string& audio) {
    if (!closing_ && connection_->is_connected() && audio_out_started_) {
      co_return co_await connection_->write_audio(audio);
    }
    // Nobody to hear it: keep the pace of real time, as a device would.
    co_await sleep(Seconds(static_cast<double>(audio.size()) / 2 / std::max(out_rate_, 1)));
    co_return false;
  }

  void clear_audio_output() { connection_->clear_audio_output(); }

 private:
  Awaitable<void> handle_client_connected() {
    if (!params_) co_return;  // the pipeline is not set up yet
    if (params_->audio_out_enabled) {
      connection_->start_audio_output(out_rate_, params_->audio_out_auto_silence);
      audio_out_started_ = true;
    }
    if (transport) co_await transport->fire("on_client_connected", connection_->pc_id());
  }

  void handle_peer_disconnected() { audio_out_started_ = false; }

  Awaitable<void> handle_client_closed() {
    audio_out_started_ = false;
    // Only a client that leaves is a disconnect; when we close, the pipeline already knows.
    if (!closing_ && transport) co_await transport->fire("on_client_disconnected", connection_->pc_id());
  }

  Awaitable<void> handle_app_message(json::value message) {
    if (!transport) co_return;
    co_await transport->fire_app_message(message, connection_->pc_id());
    if (input) co_await input->push_app_message(std::move(message));
  }

  std::shared_ptr<SmallWebRTCConnection> connection_;
  std::optional<TransportParams> params_;
  Executor executor_;
  int in_rate_ = 16000;
  int out_rate_ = 24000;
  bool closing_ = false;
  bool audio_out_started_ = false;
};

//
// Input
//

SmallWebRTCInputTransport::SmallWebRTCInputTransport(std::shared_ptr<SmallWebRTCClient> client, TransportParams params)
    : BaseInputTransport(params, {}, "SmallWebRTCInputTransport"), client_(std::move(client)) {
  client_->input = this;
}

Awaitable<void> SmallWebRTCInputTransport::setup(const FrameProcessorSetup& setup) {
  co_await BaseInputTransport::setup(setup);
  co_await client_->setup(params_, setup);
}

Awaitable<void> SmallWebRTCInputTransport::cleanup() {
  client_->stop_audio_input();
  co_await BaseInputTransport::cleanup();
  co_await client_->disconnect();
}

Awaitable<void> SmallWebRTCInputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseInputTransport::start(frame);
  client_->start_audio_input();
  co_await set_transport_ready(frame);
}

Awaitable<void> SmallWebRTCInputTransport::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseInputTransport::stop(frame);
  client_->stop_audio_input();
  co_await client_->disconnect();
}

Awaitable<void> SmallWebRTCInputTransport::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseInputTransport::cancel(frame);
  client_->stop_audio_input();
  co_await client_->disconnect();
}

Awaitable<void> SmallWebRTCInputTransport::push_app_message(json::value message) {
  co_await broadcast_frame_instance(std::make_shared<InputTransportMessageFrame>(std::move(message)));
}

//
// Output
//

SmallWebRTCOutputTransport::SmallWebRTCOutputTransport(std::shared_ptr<SmallWebRTCClient> client, TransportParams params)
    : BaseOutputTransport(params, {}, "SmallWebRTCOutputTransport"), client_(std::move(client)) {}

Awaitable<void> SmallWebRTCOutputTransport::setup(const FrameProcessorSetup& setup) {
  co_await BaseOutputTransport::setup(setup);
  co_await client_->setup(params_, setup);
  co_await client_->connect();
}

Awaitable<void> SmallWebRTCOutputTransport::cleanup() {
  co_await BaseOutputTransport::cleanup();
  co_await client_->disconnect();
}

Awaitable<void> SmallWebRTCOutputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseOutputTransport::start(frame);
  co_await set_transport_ready(frame);
}

Awaitable<void> SmallWebRTCOutputTransport::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseOutputTransport::stop(frame);
  co_await client_->disconnect();
}

Awaitable<void> SmallWebRTCOutputTransport::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseOutputTransport::cancel(frame);
  co_await client_->disconnect();
}

Awaitable<void> SmallWebRTCOutputTransport::process_frame(FramePtr frame, FrameDirection direction) {
  co_await BaseOutputTransport::process_frame(frame, direction);
  if (is<InterruptionFrame>(frame)) client_->clear_audio_output();
}

Awaitable<bool> SmallWebRTCOutputTransport::write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  co_return co_await client_->write_audio(frame->audio);
}

Awaitable<void> SmallWebRTCOutputTransport::send_message(FramePtr frame) {
  if (auto* m = frame_cast<OutputTransportMessageFrame>(frame)) {
    co_await client_->send_message(m->message);
  } else if (auto* u = frame_cast<OutputTransportMessageUrgentFrame>(frame)) {
    co_await client_->send_message(u->message);
  }
}

//
// Transport
//

SmallWebRTCTransport::SmallWebRTCTransport(std::shared_ptr<SmallWebRTCConnection> connection, TransportParams params)
    : BaseTransport(default_object_name("SmallWebRTCTransport")),
      client_(std::make_shared<SmallWebRTCClient>(std::move(connection))) {
  client_->transport = this;
  client_->init();
  input_ = std::make_shared<SmallWebRTCInputTransport>(client_, params);
  output_ = std::make_shared<SmallWebRTCOutputTransport>(client_, params);
  register_event_handler("on_client_connected");
  register_event_handler("on_client_disconnected");
  register_event_handler("on_app_message");
}

SmallWebRTCTransport::~SmallWebRTCTransport() {
  // The connection outlives the transport; its handlers must not reach into it.
  client_->transport = nullptr;
  client_->input = nullptr;
}

std::string SmallWebRTCTransport::client_id() const { return client_->connection()->pc_id(); }

Awaitable<void> SmallWebRTCTransport::fire(const std::string& event, std::string pc_id) {
  co_await call_event_handler(event, std::move(pc_id));
}

Awaitable<void> SmallWebRTCTransport::fire_app_message(json::value message, std::string pc_id) {
  co_await call_event_handler("on_app_message", std::move(message), std::move(pc_id));
}

}  // namespace pipecat

#endif  // PIPECAT_WITH_WEBRTC
