// The SmallWebRTC transport: a WebRTC client (a browser, usually) as the pipeline's audio and message peer.
// Needs a pipecat built with PIPECAT_WITH_WEBRTC.
#pragma once

#include <memory>
#include <string>

#include <boost/json.hpp>

#include "pipecat/transports/base_input.hpp"
#include "pipecat/transports/base_output.hpp"
#include "pipecat/transports/smallwebrtc/connection.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class SmallWebRTCClient;  // Glue between a connection and the two processors.

class SmallWebRTCInputTransport : public BaseInputTransport {
 public:
  SmallWebRTCInputTransport(std::shared_ptr<SmallWebRTCClient> client, TransportParams params);
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;

  /// Puts a message the client sent into the pipeline (both directions, so an RTVIProcessor ahead of the
  /// transport sees it too).
  Awaitable<void> push_app_message(boost::json::value message);

 private:
  std::shared_ptr<SmallWebRTCClient> client_;
};

class SmallWebRTCOutputTransport : public BaseOutputTransport {
 public:
  SmallWebRTCOutputTransport(std::shared_ptr<SmallWebRTCClient> client, TransportParams params);
  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

  Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) override;
  Awaitable<void> send_message(FramePtr frame) override;

 private:
  std::shared_ptr<SmallWebRTCClient> client_;
};

/// Audio and messages (RTVI included) with one WebRTC client. Video is not supported yet.
///
/// Audio is mono Opus in both directions, converted to the pipeline's rates. Create the connection from the
/// client's offer with a `SmallWebRTCRequestHandler` and hand it to the transport.
///
/// Events: on_client_connected(std::string pc_id), on_client_disconnected(std::string pc_id) (only when the
/// client leaves, not when the bot ends the session), on_app_message(boost::json::value message,
/// std::string pc_id).
class SmallWebRTCTransport : public BaseTransport {
 public:
  SmallWebRTCTransport(std::shared_ptr<SmallWebRTCConnection> connection, TransportParams params);
  ~SmallWebRTCTransport() override;

  std::shared_ptr<BaseInputTransport> input() override { return input_; }
  std::shared_ptr<BaseOutputTransport> output() override { return output_; }

  /// The id the client knows the session by.
  std::string client_id() const;

  // Fired by the client.
  Awaitable<void> fire(const std::string& event, std::string pc_id);
  Awaitable<void> fire_app_message(boost::json::value message, std::string pc_id);

 private:
  std::shared_ptr<SmallWebRTCClient> client_;
  std::shared_ptr<SmallWebRTCInputTransport> input_;
  std::shared_ptr<SmallWebRTCOutputTransport> output_;
};

}  // namespace pipecat
