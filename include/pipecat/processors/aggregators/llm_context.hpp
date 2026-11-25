// The conversation context an LLM runs inference on.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <boost/json.hpp>

#include "pipecat/adapters/llm/schemas/tools_schema.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A context message is an OpenAI-style object ({"role", "content", ...}).
/// A message specific to one LLM service is stored as
/// {"llm_specific": {"llm": <name>, "message": <its own format>}}.
using LLMContextMessage = boost::json::object;

LLMContextMessage make_llm_specific_message(const std::string& llm, boost::json::value message);
bool is_llm_specific_message(const LLMContextMessage& message);
/// The llm name of an LLM-specific message, or "".
std::string llm_specific_message_llm(const LLMContextMessage& message);

/// The text of a standard message, joining the text parts of list content.
std::string standard_message_text(const LLMContextMessage& message);

/// Message history, tools and tool choice for LLM inference.
class LLMContext {
 public:
  explicit LLMContext(boost::json::array messages = {}, std::shared_ptr<ToolsSchema> tools = nullptr,
                      boost::json::value tool_choice = nullptr);

  /// All messages.
  const boost::json::array& messages() const { return messages_; }
  boost::json::array& mutable_messages() { return messages_; }
  /// Standard messages plus those specific to `llm`. Logs an error if any
  /// message for another LLM was filtered out.
  boost::json::array get_messages(const std::optional<std::string>& llm_specific_filter = std::nullopt,
                                  bool truncate_large_values = false) const;

  const std::shared_ptr<ToolsSchema>& tools() const { return tools_; }
  const boost::json::value& tool_choice() const { return tool_choice_; }

  void add_message(LLMContextMessage message);
  void add_messages(const boost::json::array& messages);
  void set_messages(boost::json::array messages);
  void transform_messages(const std::function<boost::json::array(const boost::json::array&)>& transform);
  void set_tools(std::shared_ptr<ToolsSchema> tools) { tools_ = std::move(tools); }
  void set_tool_choice(boost::json::value tool_choice) { tool_choice_ = std::move(tool_choice); }

  /// A user message with an image, as a base64 data URL.
  static LLMContextMessage create_image_message(const std::string& image, const std::string& mime_type,
                                                const std::optional<std::string>& text = std::nullopt,
                                                const std::string& role = "user");
  /// A user message with a file: `type` is "bytes" for `file` a base64 data URL, or "url" for a URL, which stays
  /// unresolved until the provider's messages are built.
  static LLMContextMessage create_file_message(const std::string& type, const std::string& format,
                                               const std::string& file,
                                               const std::optional<std::string>& name = std::nullopt,
                                               const std::optional<std::string>& text = std::nullopt,
                                               const std::string& role = "user");
  static LLMContextMessage create_image_url_message(const std::string& url,
                                                    const std::optional<std::string>& text = std::nullopt,
                                                    const std::string& role = "user");

 private:
  boost::json::array messages_;
  std::shared_ptr<ToolsSchema> tools_;
  boost::json::value tool_choice_;
};

using LLMContextPtr = std::shared_ptr<LLMContext>;

}  // namespace pipecat
