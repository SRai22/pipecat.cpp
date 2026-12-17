#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"

/// The `system_prompt` a client sent. It comes from the client, so it must be a string of reasonable size.
inline std::optional<std::string> client_system_prompt(const boost::json::value& data) {
  if (!data.is_object()) return std::nullopt;
  auto* v = data.as_object().if_contains("system_prompt");
  if (!v || !v->is_string() || v->as_string().empty() || v->as_string().size() > 4000) return std::nullopt;
  return std::string(v->as_string());
}

/// The system prompt a client asked for in its start request (`{"system_prompt": "..."}`), or `fallback`.
inline std::string requested_system_prompt(const std::shared_ptr<pipecat::SmallWebRTCConnection>& connection, const std::string& fallback) {
  return client_system_prompt(connection->request_data()).value_or(fallback);
}

/// Lets the client change the prompt during the session, with the RTVI message `set-system-prompt`
/// (`{"system_prompt": "..."}`), answered with `{"applied": true|false}`. The worker needs `enable_rtvi`.
/// Anyone who can connect can rewrite the bot's instructions: leave this out of a public deployment.
inline void accept_system_prompt_changes(const std::shared_ptr<pipecat::PipelineWorker>& worker) {
  auto rtvi = std::dynamic_pointer_cast<pipecat::RTVIProcessor>(worker->rtvi());
  // Raw pointers: the worker owns the processor that holds this handler.
  rtvi->add_event_handler("on_client_message", [worker = worker.get(), rtvi = rtvi.get()](
                                                   pipecat::RTVIClientMessage message) -> pipecat::Awaitable<void> {
    if (message.type != "set-system-prompt") co_return;
    auto prompt = client_system_prompt(message.data);
    if (prompt)
      co_await worker->queue_frame(std::make_shared<pipecat::LLMUpdateSettingsFrame>(
          boost::json::object{{"system_instruction", *prompt}}));
    co_await rtvi->send_server_response(message, boost::json::object{{"applied", prompt.has_value()}});
  });
}
