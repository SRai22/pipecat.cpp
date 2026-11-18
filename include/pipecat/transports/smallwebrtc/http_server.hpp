// The HTTP endpoints a Pipecat web client calls to start a SmallWebRTC session (the runner's /api/offer).
// Needs a pipecat built with PIPECAT_WITH_WEBRTC.
#pragma once

#include <memory>
#include <string>

#include "pipecat/transports/smallwebrtc/request_handler.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A small HTTP server for the signalling a browser needs, on the loop it runs on:
///
/// - `POST /api/offer` (also under `/sessions/<id>/`): SDP offer in, `{"sdp","type","pc_id"}` out
/// - `PATCH /api/offer`: trickled ICE candidates in, `{"status":"success"}` out
/// - `POST /start`: `{"sessionId": ...}`; `GET /status`: `{"status":"ready","transports":["webrtc"]}`
///
/// CORS is open to every origin, as in the Python runner: this is for development, not for the internet.
/// It does not serve the prebuilt UI; point that at this server's address.
class SmallWebRTCHttpServer {
 public:
  /// `on_connection` gets each new connection, to build the transport and pipeline around it.
  SmallWebRTCHttpServer(std::shared_ptr<SmallWebRTCRequestHandler> handler,
                        SmallWebRTCRequestHandler::ConnectionCallback on_connection, std::string host = "0.0.0.0",
                        int port = 7860);
  ~SmallWebRTCHttpServer();

  /// Listens and serves until cancelled.
  Awaitable<void> run();

  /// The port in use once `run()` is listening (useful with port 0).
  int port() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pipecat
