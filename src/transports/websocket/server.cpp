#include "pipecat/transports/websocket/server.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include <cstring>

#include "pipecat/clocks/clocks.hpp"

namespace pipecat {

namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;

namespace {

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

double now_secs() { return monotonic_ns() / 1e9; }

}  // namespace

/// The listening socket and the connected client.
class WebsocketServerSession {
 public:
  WebsocketServerSession(std::string host, int port) : host_(std::move(host)), port_(port) {}

  WebsocketServerTransport* transport = nullptr;
  WebsocketServerInputTransport* input = nullptr;
  std::shared_ptr<FrameSerializer> serializer;
  std::optional<double> session_timeout;

  bool connected() const { return ws_ && ws_->is_open(); }

  Awaitable<void> start(BaseObject& owner) {
    if (server_task_) co_return;
    server_task_ = owner.create_task(serve(owner), "websocket_server");
  }

  Awaitable<void> stop(BaseObject& owner) {
    if (server_task_) co_await owner.cancel_task(std::exchange(server_task_, nullptr));
    if (acceptor_) {
      boost::system::error_code ec;
      acceptor_->close(ec);
      acceptor_.reset();
    }
    co_await close_client();
  }

  Awaitable<void> send(SerializedFrame f) {
    if (!connected()) co_return;
    while (writing_) co_await write_done_.wait();
    writing_ = true;
    boost::system::error_code ec;
    ws_->binary(f.binary);
    co_await ws_->async_write(asio::buffer(f.data), asio::redirect_error(asio::use_awaitable, ec));
    writing_ = false;
    write_done_.notify_one();
    if (ec) logger::warning("WebsocketServer: send failed: {}", ec.message());
  }

  Awaitable<void> close_client() {
    if (!ws_ || !ws_->is_open()) co_return;
    boost::system::error_code ec;
    co_await ws_->async_close(websocket::close_code::normal, asio::redirect_error(asio::use_awaitable, ec));
  }

 private:
  using Ws = websocket::stream<beast::tcp_stream>;

  Awaitable<void> serve(BaseObject& owner) {
    auto ex = co_await asio::this_coro::executor;
    tcp::resolver resolver(ex);
    auto endpoints = co_await resolver.async_resolve(host_, std::to_string(port_), asio::use_awaitable);
    auto endpoint = endpoints.begin()->endpoint();
    acceptor_ = std::make_unique<tcp::acceptor>(ex);
    acceptor_->open(endpoint.protocol());
    acceptor_->set_option(asio::socket_base::reuse_address(true));
    acceptor_->bind(endpoint);
    acceptor_->listen();
    logger::info("WebsocketServer listening on {}:{}", host_, port_);
    co_await transport->fire("on_websocket_ready");
    while (true) {
      auto socket = co_await acceptor_->async_accept(asio::use_awaitable);
      owner.create_task(handle_client(std::move(socket)), "websocket_client");
    }
  }

  Awaitable<void> handle_client(tcp::socket socket) {
    boost::system::error_code ec;
    auto remote = socket.remote_endpoint(ec);
    std::string remote_str = ec ? "unknown" : remote.address().to_string() + ":" + std::to_string(remote.port());
    logger::info("New client connection from {}", remote_str);
    auto ws = std::make_shared<Ws>(std::move(socket));
    ws->set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
    co_await ws->async_accept(asio::redirect_error(asio::use_awaitable, ec));
    if (ec) co_return;

    // One client at a time: refuse others while one is connected.
    if (connected()) {
      logger::warning("Rejecting client {}: a client is already connected", remote_str);
      co_await ws->async_close(websocket::close_reason(websocket::close_code::try_again_later,
                                                       "Server already has a connected client"),
                               asio::redirect_error(asio::use_awaitable, ec));
      co_return;
    }
    ws_ = ws;
    co_await transport->fire("on_client_connected", remote_str);
    Task timeout_task;
    if (session_timeout) timeout_task = input->create_task(session_timer(remote_str), "session_timeout");

    while (true) {
      beast::flat_buffer buffer;
      co_await ws->async_read(buffer, asio::redirect_error(asio::use_awaitable, ec));
      if (ec) break;
      if (!serializer) continue;
      SerializedFrame data{!ws->got_text(), beast::buffers_to_string(buffer.data())};
      auto frame = co_await serializer->deserialize(data);
      if (!frame) continue;
      if (auto audio = frame_ptr_cast<InputAudioRawFrame>(frame)) {
        co_await input->push_audio_frame(audio);
      } else {
        co_await input->push_frame(frame);
      }
    }
    if (timeout_task) request_cancel(timeout_task);
    if (ws_ == ws) ws_.reset();
    logger::info("Client {} disconnected", remote_str);
    co_await transport->fire("on_client_disconnected", remote_str);
  }

  Awaitable<void> session_timer(std::string remote) {
    co_await sleep(Seconds(*session_timeout));
    co_await transport->fire("on_session_timeout", remote);
  }

  std::string host_;
  int port_;
  std::unique_ptr<tcp::acceptor> acceptor_;
  std::shared_ptr<Ws> ws_;
  Task server_task_;
  bool writing_ = false;
  Condition write_done_;
};

//
// Input
//

WebsocketServerInputTransport::WebsocketServerInputTransport(WebsocketServerTransport& transport,
                                                             WebsocketServerParams params,
                                                             std::shared_ptr<WebsocketServerSession> session)
    : BaseInputTransport(params, {}, "WebsocketServerInputTransport"),
      transport_(transport),
      ws_params_(std::move(params)),
      session_(std::move(session)) {
  session_->input = this;
}

Awaitable<void> WebsocketServerInputTransport::setup(const FrameProcessorSetup& setup) {
  co_await BaseInputTransport::setup(setup);
  if (ws_params_.serializer) co_await ws_params_.serializer->setup(setup);
}

Awaitable<void> WebsocketServerInputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseInputTransport::start(frame);
  co_await session_->start(*this);
  co_await set_transport_ready(frame);
}

Awaitable<void> WebsocketServerInputTransport::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseInputTransport::stop(frame);
  co_await session_->stop(*this);
}

Awaitable<void> WebsocketServerInputTransport::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseInputTransport::cancel(frame);
  co_await session_->stop(*this);
}

Awaitable<void> WebsocketServerInputTransport::cleanup() {
  co_await BaseInputTransport::cleanup();
  co_await session_->stop(*this);
}

//
// Output
//

WebsocketServerOutputTransport::WebsocketServerOutputTransport(WebsocketServerTransport& transport,
                                                               WebsocketServerParams params,
                                                               std::shared_ptr<WebsocketServerSession> session)
    : BaseOutputTransport(params, {}, "WebsocketServerOutputTransport"),
      transport_(transport),
      ws_params_(std::move(params)),
      session_(std::move(session)) {}

Awaitable<void> WebsocketServerOutputTransport::setup(const FrameProcessorSetup& setup) {
  co_await BaseOutputTransport::setup(setup);
  send_interval_ = static_cast<double>(audio_chunk_size()) / sample_rate() / 2.0;
}

Awaitable<void> WebsocketServerOutputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseOutputTransport::start(frame);
  co_await set_transport_ready(frame);
}

Awaitable<void> WebsocketServerOutputTransport::stop(std::shared_ptr<EndFrame> frame) {
  co_await BaseOutputTransport::stop(frame);
  co_await write_frame(frame);
}

Awaitable<void> WebsocketServerOutputTransport::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await BaseOutputTransport::cancel(frame);
  co_await write_frame(frame);
}

Awaitable<void> WebsocketServerOutputTransport::process_frame(FramePtr frame, FrameDirection direction) {
  co_await BaseOutputTransport::process_frame(frame, direction);
  if (is<InterruptionFrame>(frame)) {
    co_await write_frame(frame);
    next_send_time_ = 0;
  }
}

Awaitable<void> WebsocketServerOutputTransport::write_frame(FramePtr frame) {
  if (!ws_params_.serializer) co_return;
  auto data = co_await ws_params_.serializer->serialize(frame);
  if (data) co_await session_->send(std::move(*data));
}

Awaitable<void> WebsocketServerOutputTransport::send_message(FramePtr frame) { co_await write_frame(frame); }

Awaitable<bool> WebsocketServerOutputTransport::write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  if (!session_->connected()) {
    // Keep the playback clock going so the pipeline keeps its pace.
    co_await write_audio_sleep();
    co_return false;
  }
  auto out = std::make_shared<OutputAudioRawFrame>(frame->audio, sample_rate(), params_.audio_out_channels);
  if (ws_params_.add_wav_header) out->audio = wav_header(out->audio.size(), sample_rate(), params_.audio_out_channels) + out->audio;
  co_await write_frame(out);
  co_await write_audio_sleep();
  co_return true;
}

Awaitable<void> WebsocketServerOutputTransport::write_audio_sleep() {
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
// Transport
//

WebsocketServerTransport::WebsocketServerTransport(WebsocketServerParams params, std::string host, int port)
    : BaseTransport(default_object_name("WebsocketServerTransport")),
      params_(std::move(params)),
      session_(std::make_shared<WebsocketServerSession>(std::move(host), port)) {
  session_->transport = this;
  session_->serializer = params_.serializer;
  session_->session_timeout = params_.session_timeout;
  input_ = std::make_shared<WebsocketServerInputTransport>(*this, params_, session_);
  output_ = std::make_shared<WebsocketServerOutputTransport>(*this, params_, session_);
  register_event_handler("on_client_connected");
  register_event_handler("on_client_disconnected");
  register_event_handler("on_session_timeout");
  register_event_handler("on_websocket_ready");
}

WebsocketServerTransport::~WebsocketServerTransport() = default;

Awaitable<void> WebsocketServerTransport::fire(const std::string& event, std::optional<std::string> remote) {
  if (remote) {
    co_await call_event_handler(event, *remote);
  } else {
    co_await call_event_handler(event);
  }
}

}  // namespace pipecat
