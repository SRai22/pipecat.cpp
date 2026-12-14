#pragma once

#include <memory>
#include <string>

#include "pipecat/transports/smallwebrtc/transport.hpp"

/// The system prompt a client asked for in its start request (`{"system_prompt": "..."}`), or `fallback`. It comes
/// from the client, so it must be a string of reasonable size.
inline std::string requested_system_prompt(const std::shared_ptr<pipecat::SmallWebRTCConnection>& connection, const std::string& fallback) {
  const auto& data = connection->request_data();
  if (!data.is_object()) return fallback;
  auto* v = data.as_object().if_contains("system_prompt");
  if (!v || !v->is_string() || v->as_string().empty() || v->as_string().size() > 4000) return fallback;
  return std::string(v->as_string());
}
