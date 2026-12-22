// Anthropic Messages API LLM service (raw HTTP + SSE streaming).
#pragma once

#include <map>
#include <optional>
#include <string>

#include "pipecat/adapters/llm/base_llm_adapter.hpp"
#include "pipecat/services/llm_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Converts the universal (OpenAI-format) context to the Messages API:
/// system messages move to `system`, tool results become `tool_result`
/// blocks in user messages, and assistant tool calls become `tool_use`
/// blocks. Thinking blocks of a tool-calling response are kept (by tool call
/// id) and replayed unchanged ahead of their `tool_use` blocks.
class AnthropicLLMAdapter : public BaseLLMAdapter {
 public:
  std::string id_for_llm_specific_messages() const override { return "anthropic"; }
  /// `http(s)` image and PDF URLs.
  bool supports_file_url(const std::string& url, const std::string& mime_type) const override;
  LLMInvocationParams get_llm_invocation_params(const LLMContext& context,
                                                const std::optional<std::string>& system_instruction) const override;
  boost::json::array to_provider_tools_format(const ToolsSchema& tools) const override;

  /// Remembers the thinking blocks that preceded these tool calls.
  void store_thinking(const std::vector<std::string>& tool_call_ids, boost::json::array thinking_blocks);

 private:
  std::map<std::string, boost::json::array> thinking_by_tool_call_;
};

struct AnthropicLLMOptions {
  std::string api_key;
  std::string base_url = "https://api.anthropic.com/v1";
  /// How long a streamed reply may go silent before the call fails (and is retried when nothing has arrived).
  double stream_idle_timeout_secs = 120.0;
  std::string model = "claude-opus-5-5";
  std::string api_version = "2026-10-21";
  int max_tokens = 64000;
  /// Thinking depth: "low" keeps voice replies fast; "medium" is the API default.
  std::optional<std::string> effort = "low";
  /// Server-side refusal fallback (`fallbacks: "default"`).
  bool enable_fallbacks = true;
  /// Extra request fields (sent as-is).
  boost::json::object settings;
  LLMServiceOptions llm;
};

/// Streams `{base_url}/messages`.
class AnthropicLLMService : public LLMService {
 public:
  explicit AnthropicLLMService(AnthropicLLMOptions options);

  boost::json::object build_request(const LLMContext& context, bool stream,
                                    const InferenceOptions& overrides = {});
  Awaitable<std::optional<std::string>> run_inference(const LLMContext& context, InferenceOptions options = {}) override;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override;

 private:
  std::vector<std::pair<std::string, std::string>> request_headers() const;
  AnthropicLLMAdapter& adapter() const { return static_cast<AnthropicLLMAdapter&>(get_llm_adapter()); }

  AnthropicLLMOptions anthropic_;
};

}  // namespace pipecat
