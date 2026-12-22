// Google Gemini LLM service (generateContent REST API, SSE streaming).
#pragma once

#include <map>
#include <optional>
#include <string>

#include "pipecat/adapters/llm/base_llm_adapter.hpp"
#include "pipecat/services/llm_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Converts the universal (OpenAI-format) context to Gemini `contents`:
/// system messages become the system instruction, assistant tool calls become
/// `functionCall` parts and tool results `functionResponse` parts of a user
/// turn. The thought signature of a tool call is kept (by tool call id) and
/// replayed on its `functionCall` part.
///
/// `LLMInvocationParams::messages` holds the Gemini contents.
class GeminiLLMAdapter : public BaseLLMAdapter {
 public:
  std::string id_for_llm_specific_messages() const override { return "google"; }
  /// `https` URLs on googleapis.com (the Files API).
  bool supports_file_url(const std::string& url, const std::string& mime_type) const override;
  LLMInvocationParams get_llm_invocation_params(const LLMContext& context,
                                                const std::optional<std::string>& system_instruction) const override;
  boost::json::array to_provider_tools_format(const ToolsSchema& tools) const override;

  void store_thought_signature(const std::string& tool_call_id, std::string signature);

 private:
  std::map<std::string, std::string> signature_by_tool_call_;
};

struct GeminiLLMOptions {
  std::string api_key;
  std::string base_url = "https://generativelanguage.googleapis.com/v1beta";
  /// How long a streamed reply may go silent before the call fails (and is retried when nothing has arrived).
  double stream_idle_timeout_secs = 120.0;
  std::string model = "gemini-3.8-flash";
  /// Thinking tokens, sent as `thinkingConfig.thinkingBudget` (0 asks for no thinking, which is the
  /// fastest for voice). Ignored when `thinking_level` is set; unset sends no budget.
  std::optional<int> thinking_budget = 0;
  /// Thinking level ("minimal", "low", ...), sent as `thinkingConfig.thinkingLevel`. Takes the place of
  /// `thinking_budget` when set.
  std::optional<std::string> thinking_level;
  /// Ask for thought summaries (`thinkingConfig.includeThoughts`) and push them as LLMThought frames.
  bool include_thoughts = false;
  std::optional<int> max_output_tokens;
  std::optional<double> temperature;
  /// Extra top-level request fields (sent as-is). Whenever a thinking option above is set, it replaces a
  /// `generationConfig.thinkingConfig` given here.
  boost::json::object settings;
  LLMServiceOptions llm;
};

/// Streams `{base_url}/models/{model}:streamGenerateContent`.
class GeminiLLMService : public LLMService {
 public:
  explicit GeminiLLMService(GeminiLLMOptions options);

  boost::json::object build_request(const LLMContext& context, const InferenceOptions& overrides = {});
  Awaitable<std::optional<std::string>> run_inference(const LLMContext& context, InferenceOptions options = {}) override;

  /// `generateContent` with `responseMimeType` `application/json` and `responseJsonSchema` set to
  /// `options.response_schema`. The context should carry no tools: Gemini does not accept them
  /// together with a response schema. The thinking settings, extra request fields (`GeminiLLMOptions::settings`)
  /// and the system instruction apply as for any request. The whole request is bounded by
  /// `options.timeout_secs`, 30 s when unset. Usage counts completion tokens as candidates plus
  /// thoughts, with the thoughts also in `reasoning_tokens`. The headers include
  /// `x-gemini-service-tier`, which is where Google reports the tier a request was served at.
  Awaitable<StructuredInferenceResult> run_structured_inference(const LLMContext& context,
                                                                InferenceOptions options) override;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override;

 private:
  std::vector<std::pair<std::string, std::string>> request_headers() const;
  GeminiLLMAdapter& adapter() const { return static_cast<GeminiLLMAdapter&>(get_llm_adapter()); }

  GeminiLLMOptions gemini_;
};

}  // namespace pipecat
