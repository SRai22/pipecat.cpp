#include "pipecat/utils/context/llm_context_summarization.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>

#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

const char* const DEFAULT_SUMMARIZATION_PROMPT =
    "You are summarizing a conversation between a user and an AI assistant.\n"
    "\n"
    "Your task:\n"
    "1. Create a concise summary that preserves:\n"
    "   - Key facts, decisions, and agreements\n"
    "   - Important context needed to continue the conversation\n"
    "   - User preferences and requirements mentioned\n"
    "   - Any unresolved questions or action items\n"
    "\n"
    "2. Format:\n"
    "   - Use clear, factual statements\n"
    "   - Group related information\n"
    "   - Prioritize information likely to be referenced later\n"
    "   - Keep the summary concise to fit within the specified token budget\n"
    "\n"
    "3. Omit:\n"
    "   - Greetings and small talk\n"
    "   - Redundant information\n"
    "   - Tangential discussions that were resolved\n"
    "\n"
    "The conversation transcript follows. Generate only the summary, no other text.";

std::string LLMContextSummaryConfig::summary_prompt() const {
  return summarization_prompt && !summarization_prompt->empty() ? *summarization_prompt : DEFAULT_SUMMARIZATION_PROMPT;
}

void LLMContextSummaryConfig::validate() const {
  if (target_context_tokens <= 0) throw std::invalid_argument("target_context_tokens must be positive");
  if (min_messages_after_summary < 0) throw std::invalid_argument("min_messages_after_summary must be non-negative");
}

void LLMAutoContextSummarizationConfig::normalize() {
  if (!max_context_tokens && !max_unsummarized_messages)
    throw std::invalid_argument("At least one of max_context_tokens and max_unsummarized_messages must be set");
  if (max_context_tokens && *max_context_tokens <= 0) throw std::invalid_argument("max_context_tokens must be positive");
  if (max_unsummarized_messages && *max_unsummarized_messages < 1)
    throw std::invalid_argument("max_unsummarized_messages must be at least 1");
  summary_config.validate();
  if (max_context_tokens && summary_config.target_context_tokens > *max_context_tokens)
    summary_config.target_context_tokens = static_cast<int>(*max_context_tokens * 0.8);
}

namespace context_summarization {

namespace {

constexpr int CHARS_PER_TOKEN = 4;
constexpr int TOKEN_OVERHEAD_PER_MESSAGE = 10;
constexpr int IMAGE_TOKEN_ESTIMATE = 500;

std::string str_at(const json::object& o, std::string_view key) {
  auto* v = o.if_contains(key);
  return v && v->is_string() ? std::string(v->as_string()) : std::string();
}

/// A tool message is pending while its content is the "IN_PROGRESS" sentinel or the async-started marker.
bool is_tool_message_pending(const std::string& content) {
  if (content == "IN_PROGRESS") return true;
  boost::system::error_code ec;
  auto parsed = json::parse(content, ec);
  return !ec && parsed.is_object() && str_at(parsed.as_object(), "type") == "async_tool" &&
         str_at(parsed.as_object(), "status") == "started";
}

/// The earliest index in [start, end) of a function call with no result inside that range
/// (or whose result is still pending), or -1. Summarizing such a call would orphan its result.
int earliest_unresolved_function_call(const json::array& messages, int start, int end) {
  std::map<std::string, int> pending;  // tool call id -> message index
  for (int i = start; i < end; ++i) {
    if (!messages[i].is_object() || is_llm_specific_message(messages[i].as_object())) continue;
    auto& msg = messages[i].as_object();
    auto role = str_at(msg, "role");
    if (role == "assistant") {
      if (auto* calls = msg.if_contains("tool_calls"); calls && calls->is_array())
        for (auto& c : calls->as_array())
          if (c.is_object())
            if (auto id = str_at(c.as_object(), "id"); !id.empty()) pending[id] = i;
    } else if (role == "tool") {
      auto id = str_at(msg, "tool_call_id");
      if (auto it = pending.find(id); it != pending.end() && !is_tool_message_pending(str_at(msg, "content")))
        pending.erase(it);
    } else if (role == "developer") {
      // An async tool's completion marker resolves its call.
      boost::system::error_code ec;
      auto parsed = json::parse(str_at(msg, "content"), ec);
      if (!ec && parsed.is_object() && str_at(parsed.as_object(), "type") == "async_tool" &&
          str_at(parsed.as_object(), "status") == "finished")
        pending.erase(str_at(parsed.as_object(), "tool_call_id"));
    }
  }
  int earliest = -1;
  for (auto& [_, index] : pending) earliest = earliest < 0 ? index : std::min(earliest, index);
  return earliest;
}

}  // namespace

int estimate_tokens(const std::string& text) { return static_cast<int>(text.size()) / CHARS_PER_TOKEN; }

int estimate_context_tokens(const LLMContext& context) {
  int total = 0;
  for (auto& mv : context.messages()) {
    if (!mv.is_object() || is_llm_specific_message(mv.as_object())) continue;
    auto& m = mv.as_object();
    total += TOKEN_OVERHEAD_PER_MESSAGE;
    if (auto* content = m.if_contains("content")) {
      if (content->is_string()) {
        total += estimate_tokens(std::string(content->as_string()));
      } else if (content->is_array()) {
        for (auto& item : content->as_array()) {
          if (!item.is_object()) continue;
          auto type = str_at(item.as_object(), "type");
          if (type == "text") total += estimate_tokens(str_at(item.as_object(), "text"));
          else if (type == "image_url" || type == "image") total += IMAGE_TOKEN_ESTIMATE;
        }
      }
    }
    if (auto* calls = m.if_contains("tool_calls"); calls && calls->is_array())
      for (auto& c : calls->as_array()) {
        if (!c.is_object()) continue;
        auto* fn = c.as_object().if_contains("function");
        if (fn && fn->is_object()) total += estimate_tokens(str_at(fn->as_object(), "name") + str_at(fn->as_object(), "arguments"));
      }
    if (m.contains("tool_call_id")) total += TOKEN_OVERHEAD_PER_MESSAGE;
  }
  return total;
}

LLMMessagesToSummarize get_messages_to_summarize(const LLMContext& context, int min_messages_to_keep) {
  auto& messages = context.messages();
  int count = static_cast<int>(messages.size());
  if (count <= min_messages_to_keep) return {};

  // Only messages[0] is the system prompt to preserve; system messages elsewhere are
  // mid-conversation injections and belong in the summary.
  bool first_is_system = count > 0 && messages[0].is_object() && !is_llm_specific_message(messages[0].as_object()) &&
                         str_at(messages[0].as_object(), "role") == "system";
  int start = first_is_system ? 1 : 0;
  int end = count - min_messages_to_keep;
  if (start >= end) return {};

  int unresolved = earliest_unresolved_function_call(messages, start, end);
  if (unresolved >= 0 && unresolved < end) {
    logger::info("ContextSummarization: skipping {} messages with function calls in progress", end - unresolved);
    end = unresolved;
  }
  if (start >= end) return {};

  LLMMessagesToSummarize result;
  for (int i = start; i < end; ++i) result.messages.push_back(messages[i]);
  result.last_summarized_index = end - 1;
  return result;
}

std::string format_messages_for_summary(const json::array& messages) {
  std::string out;
  auto add = [&](const std::string& part) {
    if (!out.empty()) out += "\n\n";
    out += part;
  };
  for (auto& mv : messages) {
    // Service-specific messages (thinking blocks, signatures) mean nothing as text; the
    // accompanying standard message carries the turn's content.
    if (!mv.is_object() || is_llm_specific_message(mv.as_object())) continue;
    auto& m = mv.as_object();
    auto role = str_at(m, "role");
    if (role.empty()) role = "unknown";
    std::string text;
    if (auto* content = m.if_contains("content")) {
      if (content->is_string()) {
        text = std::string(content->as_string());
      } else if (content->is_array()) {
        for (auto& item : content->as_array())
          if (item.is_object() && str_at(item.as_object(), "type") == "text")
            text += (text.empty() ? "" : " ") + str_at(item.as_object(), "text");
      } else {
        text = json::serialize(*content);
      }
    }
    // A tool message is written once, as its TOOL_RESULT line below.
    if (!text.empty() && role != "tool") {
      std::string upper = role;
      std::ranges::transform(upper, upper.begin(), [](unsigned char c) { return std::toupper(c); });
      add(upper + ": " + text);
    }
    if (auto* calls = m.if_contains("tool_calls"); calls && calls->is_array())
      for (auto& c : calls->as_array()) {
        if (!c.is_object()) continue;
        auto* fn = c.as_object().if_contains("function");
        if (!fn || !fn->is_object()) continue;
        auto name = str_at(fn->as_object(), "name");
        add("TOOL_CALL: " + (name.empty() ? "unknown" : name) + "(" + str_at(fn->as_object(), "arguments") + ")");
      }
    if (role == "tool") {
      auto id = str_at(m, "tool_call_id");
      add("TOOL_RESULT[" + (id.empty() ? "unknown" : id) + "]: " + text);
    }
  }
  return out;
}

}  // namespace context_summarization

}  // namespace pipecat
