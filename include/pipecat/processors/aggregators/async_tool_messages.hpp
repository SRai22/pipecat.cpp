// The message protocol an LLM context uses for asynchronous tool calls (cancel_on_interruption = false).
//
// A "started" message (role "tool") stands in for the result while the call runs. Intermediate results and the
// final result or cancellation notice arrive as developer messages, so a result that comes after the
// conversation moved on still reaches the model. A result that arrives first settles the started message in
// place, as for a synchronous call.
#pragma once

#include <boost/json.hpp>
#include <optional>
#include <string>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE::async_tool_messages {

/// Guidance for the system instruction whenever an async tool is registered.
extern const char* const ASYNC_TOOL_INSTRUCTIONS;

enum class Kind { Started, Intermediate, Final };

struct Payload {
  Kind kind = Kind::Started;
  std::string tool_call_id;
  std::string description;
  std::optional<std::string> result;  ///< Unset for a started message.
};

boost::json::object build_started_message(const std::string& tool_call_id);
boost::json::object build_intermediate_result_message(const std::string& tool_call_id, const std::string& result);
boost::json::object build_final_result_message(const std::string& tool_call_id, const std::string& result);
/// Settles a cancelled call the way a final result does, with a cancellation notice in place of a result.
boost::json::object build_cancelled_message(const std::string& tool_call_id);

/// Decodes an async-tool message, or nullopt for any other message.
std::optional<Payload> parse_message(const boost::json::value& message);

}  // namespace pipecat::async_tool_messages
