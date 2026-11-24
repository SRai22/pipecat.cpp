// Transports over a single WebSocket connection: one we open (client) or one
// a web server already accepted (session, the counterpart of Python's
// FastAPIWebsocketTransport).
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "pipecat/transports/websocket/server.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A RIFF/WAV header for 16-bit PCM of `data_size` bytes.
std::string wav_header(size_t data_size, int sample_rate, int channels);

/// The connection shared by a transport's input and output.
struct WebsocketLink {
  std::unique_ptr<WebsocketClient> connection;
  bool connected() const { return connection && connection->is_open(); }
};

class WebsocketConnectionTransport;

class WebsocketConnectionInput : public BaseInputTransport {
 public:
  WebsocketConnectionInput(WebsocketConnectionTransport& transport, WebsocketServerParams params,
                           std::shared_ptr<WebsocketLink> link);
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> cleanup() override;

 private:
  Awaitable<void> receive_loop();
  Awaitable<void> session_timer();
  Awaitable<void> stop_receiving();

  WebsocketConnectionTransport& transport_;
  WebsocketServerParams ws_params_;
  std::shared_ptr<WebsocketLink> link_;
  Task receive_task_;
  Task timeout_task_;
};

class WebsocketConnectionOutput : public BaseOutputTransport {
 public:
  WebsocketConnectionOutput(WebsocketServerParams params, std::shared_ptr<WebsocketLink> link);
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

  Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) override;
  Awaitable<void> send_message(FramePtr frame) override;

 private:
  /// Whether the transport took the frame (a serializer that emits no payload has still taken it).
  Awaitable<bool> write_frame(FramePtr frame);
  Awaitable<void> write_audio_sleep();
  Awaitable<void> close_connection();

  WebsocketServerParams ws_params_;
  std::shared_ptr<WebsocketLink> link_;
  double send_interval_ = 0;
  double next_send_time_ = 0;
};

/// Opens the connection when the pipeline starts (`connect`), then exchanges
/// serialized frames over it. Closing happens when the output stops.
///
/// Events: on_connected(), on_disconnected() for a client;
/// on_client_connected(), on_client_disconnected(), on_session_timeout() for a session.
class WebsocketConnectionTransport : public BaseTransport {
 public:
  using ConnectFn = std::function<Awaitable<std::unique_ptr<WebsocketClient>>()>;

  WebsocketConnectionTransport(WebsocketServerParams params, ConnectFn connect, const char* type_name,
                               std::string connected_event, std::string disconnected_event);

  std::shared_ptr<BaseInputTransport> input() override { return input_; }
  std::shared_ptr<BaseOutputTransport> output() override { return output_; }

  /// Used by the input.
  Awaitable<void> connect();
  Awaitable<void> fire(const std::string& event);
  const std::string& connected_event() const { return connected_event_; }
  const std::string& disconnected_event() const { return disconnected_event_; }

 private:
  ConnectFn connect_;
  std::string connected_event_;
  std::string disconnected_event_;
  std::shared_ptr<WebsocketLink> link_;
  std::shared_ptr<WebsocketConnectionInput> input_;
  std::shared_ptr<WebsocketConnectionOutput> output_;
};

/// Connects to a WebSocket server (`ws://` or `wss://`).
class WebsocketClientTransport : public WebsocketConnectionTransport {
 public:
  WebsocketClientTransport(WebsocketServerParams params, std::string url, Headers headers = {});
};

/// Wraps a connection the host's own web server accepted, e.g. one obtained
/// with `WebsocketClient::accept()` in a Beast listener that also serves
/// other routes.
class WebsocketSessionTransport : public WebsocketConnectionTransport {
 public:
  WebsocketSessionTransport(WebsocketServerParams params, std::unique_ptr<WebsocketClient> connection);
};

}  // namespace pipecat
