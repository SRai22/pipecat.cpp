// LLM service running llama.cpp inside the process. Needs -DPIPECAT_WITH_LLAMA=ON.
#pragma once

#include <memory>
#include <string>

#include "pipecat/services/llm_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A GGUF model's weights and chat template, loaded once and shared by any number of services.
class LlamaCppModel {
 public:
  /// Loads the file, which blocks for as long as it takes to read it. Throws std::runtime_error.
  /// `gpu_layers` only matters in a build whose ggml has a GPU backend.
  static std::shared_ptr<LlamaCppModel> load(const std::string& path, int gpu_layers = 0);
  ~LlamaCppModel();

  struct Impl;
  Impl& impl() const { return *impl_; }

 private:
  explicit LlamaCppModel(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

struct LlamaCppLLMOptions {
  std::shared_ptr<LlamaCppModel> model;
  /// Tokens the prompt and the answer may take together. Memory grows with it.
  int context_size = 4096;
  /// CPU threads for inference.
  int threads = 4;
  /// `temperature`, `top_p`, `max_tokens` and `seed`.
  boost::json::object settings;
  LLMServiceOptions llm;
};

/// Streams replies from a model in this process, with the model's own chat template and tool-call format.
///
/// Inference runs on a background thread, one token (or 64 prompt tokens) at a time, so an interruption
/// takes effect after the step in progress. The prompt shared with the previous request is not
/// evaluated again. Text only, and a model's reasoning is switched off or kept out of the reply.
class LlamaCppLLMService : public LLMService {
 public:
  explicit LlamaCppLLMService(LlamaCppLLMOptions options);
  ~LlamaCppLLMService() override;

  /// Uses its own context, so it may run beside the pipeline's inference.
  Awaitable<std::optional<std::string>> run_inference(const LLMContext& context, InferenceOptions options = {}) override;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override;

 private:
  struct Session;
  struct Request;
  std::shared_ptr<Session> new_session() const;
  std::shared_ptr<Request> make_request(const LLMContext& context, const InferenceOptions& overrides);

  LlamaCppLLMOptions llama_;
  /// The pipeline's context, whose cache carries over between turns.
  std::shared_ptr<Session> session_;
};

}  // namespace pipecat
