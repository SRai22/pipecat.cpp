// Converts the universal LLMContext into a provider's request format.
#pragma once

#include <optional>
#include <string>

#include <boost/json.hpp>

#include "pipecat/processors/aggregators/llm_context.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// What a provider needs to run inference on a context.
struct LLMInvocationParams {
  boost::json::array messages;
  boost::json::array tools;  ///< Empty when there are none.
  boost::json::value tool_choice;
  std::optional<std::string> system_instruction;
};

class BaseLLMAdapter {
 public:
  virtual ~BaseLLMAdapter() = default;
  /// Name used for LLM-specific messages addressed to this provider.
  virtual std::string id_for_llm_specific_messages() const = 0;
  virtual LLMInvocationParams get_llm_invocation_params(const LLMContext& context,
                                                        const std::optional<std::string>& system_instruction) const = 0;
  virtual boost::json::array to_provider_tools_format(const ToolsSchema& tools) const = 0;
  /// Whether the provider reads a `file_url` of this type itself. Other file URLs are fetched and sent inline.
  virtual bool supports_file_url(const std::string& /*url*/, const std::string& /*mime_type*/) const { return false; }
  /// The messages for logging, with large values (images, audio) shortened.
  boost::json::array get_messages_for_logging(const LLMContext& context) const {
    return context.get_messages(id_for_llm_specific_messages(), true);
  }
};

/// OpenAI chat completions format. The universal format is OpenAI's, so
/// messages pass through; LLM-specific messages for "openai" are unwrapped.
class OpenAILLMAdapter : public BaseLLMAdapter {
 public:
  std::string id_for_llm_specific_messages() const override { return "openai"; }
  /// `http(s)` image URLs.
  bool supports_file_url(const std::string& url, const std::string& mime_type) const override;
  LLMInvocationParams get_llm_invocation_params(const LLMContext& context,
                                                const std::optional<std::string>& system_instruction) const override;
  boost::json::array to_provider_tools_format(const ToolsSchema& tools) const override;
};

}  // namespace pipecat
