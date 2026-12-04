#ifdef PIPECAT_WITH_WEBRTC

#include "pipecat/transports/smallwebrtc/request_handler.hpp"

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

std::string required_string(const json::object& obj, const char* key) {
  auto* v = obj.if_contains(key);
  if (!v || !v->is_string()) throw std::invalid_argument(std::string("missing string field '") + key + "'");
  return std::string(v->as_string());
}

std::optional<std::string> optional_string(const json::object& obj, const char* key) {
  auto* v = obj.if_contains(key);
  if (!v || v->is_null()) return std::nullopt;
  if (!v->is_string()) throw std::invalid_argument(std::string("field '") + key + "' must be a string");
  return std::string(v->as_string());
}

}  // namespace

SmallWebRTCRequest SmallWebRTCRequest::from_json(const json::value& body) {
  if (!body.is_object()) throw std::invalid_argument("the request must be a JSON object");
  auto& obj = body.as_object();
  SmallWebRTCRequest request;
  request.sdp = required_string(obj, "sdp");
  request.type = required_string(obj, "type");
  request.pc_id = optional_string(obj, "pc_id");
  if (auto* v = obj.if_contains("restart_pc"); v && v->is_bool()) request.restart_pc = v->as_bool();
  // Both spellings, as upstream.
  if (auto* v = obj.if_contains("request_data")) {
    request.request_data = *v;
  } else if (auto* v2 = obj.if_contains("requestData")) {
    request.request_data = *v2;
  }
  return request;
}

SmallWebRTCPatchRequest SmallWebRTCPatchRequest::from_json(const json::value& body) {
  if (!body.is_object()) throw std::invalid_argument("the request must be a JSON object");
  auto& obj = body.as_object();
  SmallWebRTCPatchRequest request;
  request.pc_id = required_string(obj, "pc_id");
  auto* list = obj.if_contains("candidates");
  if (!list || !list->is_array()) throw std::invalid_argument("missing array field 'candidates'");
  for (auto& item : list->as_array()) {
    if (!item.is_object()) throw std::invalid_argument("a candidate must be a JSON object");
    auto& c = item.as_object();
    IceCandidate candidate;
    candidate.candidate = required_string(c, "candidate");
    candidate.sdp_mid = optional_string(c, "sdp_mid").value_or("");
    if (auto* v = c.if_contains("sdp_mline_index"); v && v->is_int64()) candidate.sdp_mline_index = static_cast<int>(v->as_int64());
    request.candidates.push_back(std::move(candidate));
  }
  return request;
}

SmallWebRTCRequestHandler::SmallWebRTCRequestHandler(std::vector<IceServer> ice_servers, ConnectionMode connection_mode)
    : ice_servers_(std::move(ice_servers)), connection_mode_(connection_mode) {}

Awaitable<SmallWebRTCAnswer> SmallWebRTCRequestHandler::handle_web_request(SmallWebRTCRequest request,
                                                                          ConnectionCallback callback) {
  auto& pcs = *connections_;
  const auto& pc_id = request.pc_id;

  if (connection_mode_ == ConnectionMode::Single && !pcs.empty()) {
    auto& existing = pcs.begin()->second;
    if (pc_id && existing->pc_id() != *pc_id) {
      logger::warning("Connection pc_id mismatch: existing={}, received={}", existing->pc_id(), *pc_id);
      throw SmallWebRTCRequestError(400, "PC ID mismatch with existing connection");
    }
    if (!pc_id) {
      logger::warning("Cannot create new connection: existing connection found but no pc_id received");
      throw SmallWebRTCRequestError(400, "Cannot create new connection with existing connection active");
    }
  }

  std::shared_ptr<SmallWebRTCConnection> connection;
  if (pc_id) {
    if (auto it = pcs.find(*pc_id); it != pcs.end()) connection = it->second;
  }

  std::string old_id;
  if (connection) {
    logger::info("Reusing existing connection for pc_id: {}", *pc_id);
    old_id = connection->pc_id();
    co_await connection->renegotiate(request.sdp, request.type, request.restart_pc.value_or(false));
  } else {
    connection = std::make_shared<SmallWebRTCConnection>(co_await asio::this_coro::executor, ice_servers_);
    co_await connection->initialize(request.sdp, request.type);
    connection->add_event_handler("closed", [connections = std::weak_ptr<Connections>(connections_), id = connection.get()]() {
      // The id changes when a connection is restarted, so look the connection up rather than trust a copy.
      if (auto pcs = connections.lock()) {
        std::erase_if(*pcs, [id](auto& entry) { return entry.second.get() == id; });
      }
    });
    connection->set_request_data(request.request_data);
    if (callback) {
      try {
        co_await callback(connection);
      } catch (const std::exception& e) {
        logger::error("Connection callback failed for peer {}: {}", connection->pc_id(), e.what());
      }
    }
  }

  auto answer = connection->get_answer();
  if (!answer) throw std::runtime_error("SmallWebRTC connection produced no SDP answer");
  // A restarted connection has a new id.
  if (!old_id.empty() && old_id != answer->pc_id) pcs.erase(old_id);
  pcs[answer->pc_id] = connection;
  co_return *answer;
}

Awaitable<void> SmallWebRTCRequestHandler::handle_patch_request(SmallWebRTCPatchRequest request) {
  auto it = connections_->find(request.pc_id);
  if (it == connections_->end()) throw SmallWebRTCRequestError(404, "Peer connection not found");
  auto connection = it->second;
  for (auto& candidate : request.candidates) co_await connection->add_ice_candidate(std::move(candidate));
}

Awaitable<void> SmallWebRTCRequestHandler::close() {
  auto all = std::exchange(*connections_, {});
  for (auto& [id, connection] : all) co_await connection->disconnect();
}

}  // namespace pipecat

#endif  // PIPECAT_WITH_WEBRTC
