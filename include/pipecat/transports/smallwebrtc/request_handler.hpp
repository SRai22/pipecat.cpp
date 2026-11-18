// Turns the client's signalling requests (SDP offer, ICE candidates) into SmallWebRTC connections.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/transports/smallwebrtc/connection.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// The body of `POST /api/offer`.
struct SmallWebRTCRequest {
  std::string sdp;
  std::string type;
  std::optional<std::string> pc_id;
  std::optional<bool> restart_pc;
  /// Anything the client sent along (`request_data` or `requestData`), for the bot to use.
  boost::json::value request_data;

  /// Throws std::invalid_argument when `sdp` or `type` is missing.
  static SmallWebRTCRequest from_json(const boost::json::value& body);
};

/// The body of `PATCH /api/offer`.
struct SmallWebRTCPatchRequest {
  std::string pc_id;
  std::vector<IceCandidate> candidates;

  /// Throws std::invalid_argument when the body is malformed.
  static SmallWebRTCPatchRequest from_json(const boost::json::value& body);
};

enum class ConnectionMode {
  Single,    ///< Only one active connection.
  Multiple,  ///< Several at once.
};

/// A request the client got wrong; `status` is the HTTP status to answer with.
class SmallWebRTCRequestError : public std::runtime_error {
 public:
  SmallWebRTCRequestError(int status, const std::string& detail) : std::runtime_error(detail), status(status) {}
  int status;
};

/// Creates a connection per offer, reuses it when the offer names a known `pc_id` (a renegotiation), and
/// passes ICE candidate patches on to it.
class SmallWebRTCRequestHandler {
 public:
  using ConnectionCallback = std::function<Awaitable<void>(std::shared_ptr<SmallWebRTCConnection>)>;

  explicit SmallWebRTCRequestHandler(std::vector<IceServer> ice_servers = {},
                                     ConnectionMode connection_mode = ConnectionMode::Multiple);

  void update_ice_servers(std::vector<IceServer> ice_servers) { ice_servers_ = std::move(ice_servers); }

  /// Answers an offer. For a new connection `callback` runs first, so the bot can hook its transport up
  /// (and start its pipeline as a task of its own) before the answer goes back. It must run on the
  /// caller's executor, which the connection also uses.
  Awaitable<SmallWebRTCAnswer> handle_web_request(SmallWebRTCRequest request, ConnectionCallback callback);

  /// Adds the candidates. Throws SmallWebRTCRequestError(404) for an unknown `pc_id`.
  Awaitable<void> handle_patch_request(SmallWebRTCPatchRequest request);

  /// Disconnects every connection.
  Awaitable<void> close();

 private:
  using Connections = std::map<std::string, std::shared_ptr<SmallWebRTCConnection>>;

  std::vector<IceServer> ice_servers_;
  ConnectionMode connection_mode_;
  // Shared with the connections' `closed` handlers, which may outlive the request handler.
  std::shared_ptr<Connections> connections_ = std::make_shared<Connections>();
};

}  // namespace pipecat
