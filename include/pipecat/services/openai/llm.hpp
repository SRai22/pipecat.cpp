// OpenAI (and OpenAI-compatible) chat completions LLM service.
#pragma once

#include <string>

#include "pipecat/services/llm_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct OpenAILLMOptions {
  std::string api_key;
  /// Chat completions endpoint base; any OpenAI-compatible server works.
  std::string base_url = "https://api.openai.com/v1";
  /// How long a streamed reply may go silent before the call fails (and is retried when nothing has arrived).
  double stream_idle_timeout_secs = 120.0;
  std::string model = "gpt-4.1";
  /// Extra settings sent with each request (temperature, max_tokens, seed, ...).
  boost::json::object settings;
  /// Extra HTTP headers (e.g. OpenAI-Organization).
  std::vector<std::pair<std::string, std::string>> headers;
  LLMServiceOptions llm;
};

/// Streams chat completions from `{base_url}/chat/completions`.
///
/// Many providers expose the same API (Groq, Together, OpenRouter, DeepSeek,
/// Fireworks, Ollama, vLLM...); point `base_url` at them.
class OpenAILLMService : public LLMService {
 public:
  explicit OpenAILLMService(OpenAILLMOptions options, const char* type_name = "OpenAILLMService");

  /// The JSON request body for a context.
  virtual boost::json::object build_chat_completion_params(const LLMContext& context,
                                                           const InferenceOptions& overrides = {});

  Awaitable<std::optional<std::string>> run_inference(const LLMContext& context, InferenceOptions options = {}) override;

  /// Chat completions with `response_format` `json_schema` (strict) for `options.response_schema`. The
  /// schema is sent as given, so it must already be valid for strict mode (`additionalProperties`
  /// false, every property required), and the context should carry no tools.
  /// Settings such as `reasoning_effort` ride along from the service's settings. `options.timeout_secs`
  /// bounds the whole request; without it only connecting is bounded.
  Awaitable<StructuredInferenceResult> run_structured_inference(const LLMContext& context,
                                                                InferenceOptions options) override;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override;
  std::vector<std::pair<std::string, std::string>> request_headers() const;

  OpenAILLMOptions openai_options_;
};

}  // namespace pipecat
