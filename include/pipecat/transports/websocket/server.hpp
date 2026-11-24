// A WebSocket server transport serving one client at a time.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/serializers/base_serializer.hpp"
#include "pipecat/transports/base_input.hpp"
#include "pipecat/transports/base_output.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct WebsocketServerParams : TransportParams {
  /// Converts frames to and from the wire. Required to exchange audio.
  std::shared_ptr<FrameSerializer> serializer;
  /// Prefix audio sent to the client with a WAV header.
  bool add_wav_header = false;
  /// Fires on_session_timeout this many seconds after a client connects.
  std::optional<double> session_timeout;
};

class WebsocketServerTransport;

/// Server-side state shared by the input and output processors.
class WebsocketServerSession;

class WebsocketServerInputTransport : public BaseInputTransport {
 public:
  WebsocketServerInputTransport(WebsocketServerTransport& transport, WebsocketServerParams params,
                                std::shared_ptr<WebsocketServerSession> session);
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> cleanup() override;

 private:
  WebsocketServerTransport& transport_;
  WebsocketServerParams ws_params_;
  std::shared_ptr<WebsocketServerSession> session_;
};

class WebsocketServerOutputTransport : public BaseOutputTransport {
 public:
  WebsocketServerOutputTransport(WebsocketServerTransport& transport, WebsocketServerParams params,
                                 std::shared_ptr<WebsocketServerSession> session);
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

  Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) override;
  Awaitable<void> send_message(FramePtr frame) override;

 private:
  /// Whether the transport took the frame (a serializer that emits no payload has still taken it).
  Awaitable<bool> write_frame(FramePtr frame);
  Awaitable<void> write_audio_sleep();

  WebsocketServerTransport& transport_;
  WebsocketServerParams ws_params_;
  std::shared_ptr<WebsocketServerSession> session_;
  double send_interval_ = 0;
  double next_send_time_ = 0;
};

/// Listens on host:port and connects one client at a time to the pipeline.
///
/// Events: on_client_connected(std::string remote), on_client_disconnected(std::string remote),
/// on_session_timeout(std::string remote), on_websocket_ready()
class WebsocketServerTransport : public BaseTransport {
 public:
  WebsocketServerTransport(WebsocketServerParams params, std::string host = "localhost", int port = 8765);
  ~WebsocketServerTransport() override;

  std::shared_ptr<BaseInputTransport> input() override { return input_; }
  std::shared_ptr<BaseOutputTransport> output() override { return output_; }

  // Fired by the session.
  Awaitable<void> fire(const std::string& event, std::optional<std::string> remote = std::nullopt);

 private:
  WebsocketServerParams params_;
  std::shared_ptr<WebsocketServerSession> session_;
  std::shared_ptr<WebsocketServerInputTransport> input_;
  std::shared_ptr<WebsocketServerOutputTransport> output_;
};

}  // namespace pipecat
