#include "pipecat/processors/aggregators/async_tool_messages.hpp"

namespace json = boost::json;

namespace pipecat::inline PIPECAT_ABI_NAMESPACE::async_tool_messages {

namespace {

constexpr const char* PAYLOAD_TYPE = "async_tool";
constexpr const char* STATUS_RUNNING = "running";
constexpr const char* STATUS_FINISHED = "finished";

// Says only what the model must act on, and not what shape the result will arrive in: a model told the shape
// of a message tends to produce one, by calling the tool again with the payload as arguments.
constexpr const char* STARTED_DESCRIPTION =
    "This tool is still running. You will be given its result later. Do not call it "
    "again and do not invent a result in the meantime.";

constexpr const char* INTERMEDIATE_DESCRIPTION =
    "This is a partial result and the task is still running. More may follow. Do not "
    "call this tool again and do not treat this as the final answer.";

// Names the tool call as what was cancelled: a bare "CANCELLED" reads as a statement about whatever the tool
// looks up, and a model relaying it tells the user their order was cancelled.
constexpr const char* CANCELLED_RESULT = "CANCELLED: this tool call was cancelled before it returned a result";

constexpr const char* CANCELLED_DESCRIPTION =
    "The asynchronous task associated with this tool_call_id was cancelled "
    "before it produced a result, either because it ran past its deadline or "
    "because cancellation was requested. No further results will arrive for "
    "this tool_call_id. If the user is still waiting on it, tell them it did "
    "not complete rather than leaving it unanswered.";

constexpr const char* FINAL_DESCRIPTION =
    "This is the final result for the asynchronous task associated with this "
    "tool_call_id. The task has completed. No further results will arrive for "
    "this tool_call_id. You must convey this result to the user, even if the "
    "conversation has moved on. Never leave it unsaid. If the user has said "
    "something you have not answered yet, first finish responding to that, "
    "then deliver the result at the end of your response; if you have already "
    "answered, deliver just the result and do not repeat your earlier reply. "
    "How you deliver it depends on its size: if the result is short, simply "
    "state it; if it is long or complex, name what has come back and offer "
    "the details. Convey it once; do not repeat it in later responses.";

json::object to_message(Kind kind, const std::string& tool_call_id, const char* status, const char* description,
                        const std::optional<std::string>& result) {
  json::object payload{{"type", PAYLOAD_TYPE},
                       {"status", status},
                       {"tool_call_id", tool_call_id},
                       {"description", description}};
  if (result) payload["result"] = *result;
  auto content = json::serialize(payload);
  if (kind == Kind::Started)
    return {{"role", "tool"}, {"content", content}, {"tool_call_id", tool_call_id}};
  return {{"role", "developer"}, {"content", content}};
}

}  // namespace

const char* const ASYNC_TOOL_INSTRUCTIONS =
    "ASYNC TOOLS:\n"
    "Some of your tools keep running after you have replied. Their results arrive later as "
    "messages in the conversation, on whatever turn happens to be in progress by then.\n\n"
    "A result that has arrived is owed to the user, whatever the conversation has moved on to. "
    "If the user has said something you have not answered yet, answer that first, then add the "
    "result at the end of that same reply \xE2\x80\x94 never before your answer. If you have already "
    "answered everything the user said, deliver just the result \xE2\x80\x94 do not repeat or rephrase "
    "your earlier reply. State a short result outright; for a long one, say what came back and "
    "offer the details. Say it once, and do not repeat it in later replies.";

json::object build_started_message(const std::string& id) {
  return to_message(Kind::Started, id, STATUS_RUNNING, STARTED_DESCRIPTION, std::nullopt);
}

json::object build_intermediate_result_message(const std::string& id, const std::string& result) {
  return to_message(Kind::Intermediate, id, STATUS_RUNNING, INTERMEDIATE_DESCRIPTION, result);
}

json::object build_final_result_message(const std::string& id, const std::string& result) {
  return to_message(Kind::Final, id, STATUS_FINISHED, FINAL_DESCRIPTION, result);
}

json::object build_cancelled_message(const std::string& id) {
  return to_message(Kind::Final, id, STATUS_FINISHED, CANCELLED_DESCRIPTION, CANCELLED_RESULT);
}

std::optional<Payload> parse_message(const json::value& message) {
  if (!message.is_object()) return std::nullopt;
  auto& m = message.as_object();
  auto str = [](const json::object& o, const char* key) -> const json::string* {
    auto* v = o.if_contains(key);
    return v && v->is_string() ? &v->as_string() : nullptr;
  };
  auto* role = str(m, "role");
  if (!role || (*role != "tool" && *role != "developer")) return std::nullopt;
  auto* content = str(m, "content");
  if (!content) return std::nullopt;
  boost::system::error_code ec;
  auto parsed = json::parse(*content, ec);
  if (ec || !parsed.is_object()) return std::nullopt;
  auto& p = parsed.as_object();
  auto* type = str(p, "type");
  auto* id = str(p, "tool_call_id");
  auto* status = str(p, "status");
  if (!type || *type != PAYLOAD_TYPE || !id || !status || (*status != STATUS_RUNNING && *status != STATUS_FINISHED))
    return std::nullopt;
  Payload out;
  out.tool_call_id = std::string(*id);
  if (auto* d = str(p, "description")) out.description = std::string(*d);
  if (auto* r = str(p, "result")) out.result = std::string(*r);
  out.kind = !out.result ? Kind::Started : *status == STATUS_FINISHED ? Kind::Final : Kind::Intermediate;
  return out;
}

}  // namespace pipecat::async_tool_messages
