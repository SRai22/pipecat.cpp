// Base class for LLM services, with function calling.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/adapters/llm/base_llm_adapter.hpp"
#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/expressive/instructions.hpp"
#include "pipecat/services/ai_service.hpp"
#include "pipecat/services/llm_extension.hpp"
#include "pipecat/turns/speculation_gate.hpp"
#include "pipecat/utils/file_resolver.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class LLMService;

/// What a function call handler receives.
struct FunctionCallParams {
  std::string function_name;
  std::string tool_call_id;
  boost::json::object arguments;
  LLMService* llm = nullptr;
  LLMContextPtr context;
  PipelineWorker* pipeline_worker = nullptr;
  /// Report the result. Call it once (or, for async calls, with is_final=false
  /// for intermediate results first). Calls after the service is cleaned up are ignored.
  FunctionCallResultCallback result_callback;
};

struct LLMServiceOptions {
  std::optional<std::string> name;
  /// Run the function calls of one response in parallel (default) or in order.
  bool run_in_parallel = true;
  /// Run inference once after all the parallel calls of a batch complete.
  bool group_parallel_tools = true;
  /// Cancel function calls that run longer than this.
  std::optional<double> function_call_timeout_secs;
  /// Appended as a system message to every inference.
  std::optional<std::string> system_instruction;
  /// Expressive conversation: when set, the LLM is taught the expression tags the TTS service
  /// performs (its TTSMetadataFrame), offered and guided by this policy, so it writes them.
  std::optional<ExpressionPolicy> expression_policy;
  /// Fetches the files behind URLs in the context that the provider cannot read itself. A default `FileResolver`
  /// (public `data:` and `http(s)` URLs) is created when unset; set one to add stored files or trusted networks,
  /// or to share its cache between services.
  std::shared_ptr<FileResolver> file_resolver;
};

/// Overrides for a one-shot inference (`run_inference()`).
/// Whole-request limit for a non-streaming completion when `InferenceOptions::timeout_secs` is unset.
inline constexpr double DEFAULT_INFERENCE_TIMEOUT_SECS = 120.0;

struct InferenceOptions {
  /// Cap on the response length.
  std::optional<int> max_tokens;
  /// Replaces the service's system instruction.
  std::optional<std::string> system_instruction;
  /// A JSON schema the response must follow (structured output). Only `run_structured_inference()`
  /// uses it.
  std::optional<boost::json::object> response_schema;
  /// Name of the schema, for providers that want one (OpenAI's `json_schema.name`).
  std::string response_schema_name = "response";
  /// Total time allowed for the request, from sending it to reading the whole response. Unset uses
  /// the service's own default (none for most; Gemini allows 30 s).
  std::optional<double> timeout_secs;
};

/// What a structured inference returns.
struct StructuredInferenceResult {
  /// The response text, parsed as JSON.
  boost::json::value parsed;
  /// The response text as received.
  std::string text;
  LLMTokenUsage usage;
  /// The HTTP response headers, unmodified (for example Gemini's `x-gemini-service-tier`).
  Headers headers;
};

/// Base class for LLM services.
///
/// Subclasses implement `process_context()`, which runs inference on an
/// LLMContextFrame's context and pushes LLMFullResponseStartFrame, LLMTextFrames
/// and LLMFullResponseEndFrame, calling `run_function_calls()` for tool calls.
///
/// Events: on_function_calls_started(std::vector<FunctionCallFromLLM>),
/// on_function_calls_cancelled(std::vector<FunctionCallFromLLM>), on_completion_timeout()
class LLMService : public AIService {
 public:
  static constexpr const char* FUNCTION_CALL_ERROR_MESSAGE_TEMPLATE =
      "The function `{}` failed and returned no result.";

  LLMService(boost::json::object settings, LLMServiceOptions options, std::unique_ptr<BaseLLMAdapter> adapter,
             const char* type_name);
  ~LLMService() override;

  BaseLLMAdapter& get_llm_adapter() const { return *adapter_; }
  const std::optional<std::string>& system_instruction() const { return options_.system_instruction; }
  void append_system_instruction(const std::string& instruction);

  /// Attaches an extension. Returns false, and attaches nothing, if the service already has one of
  /// its class or the extension belongs to another service.
  bool add_extension(std::shared_ptr<LLMExtension> extension);
  /// The attached extension of class `T`, or null.
  template <typename T>
  T* get_extension() const {
    for (auto& e : extensions_)
      if (auto* t = dynamic_cast<T*>(e.get())) return t;
    return nullptr;
  }

  /// Registers a handler for `function_name` ("" handles every function
  /// without its own handler).
  /// `cancellable_by_llm` advertises a `cancel_<name>` tool beside the function (see
  /// `AsyncToolLLMExtension`); it needs `cancel_on_interruption = false`.
  void register_function(const std::string& function_name, FunctionCallHandler handler,
                         bool cancel_on_interruption = true, std::optional<double> timeout_secs = std::nullopt,
                         bool cancellable_by_llm = false);
  void unregister_function(const std::string& function_name);
  bool has_function(const std::string& function_name) const;

  /// A function call in flight.
  struct RunningFunctionCall {
    std::string function_name;
    std::string tool_call_id;
    boost::json::object arguments;
    bool cancellable_by_llm = false;
  };
  std::vector<RunningFunctionCall> running_function_calls() const;
  /// Cancels the call in flight with `tool_call_id`: its handler is cancelled, the call is settled
  /// downstream as cancelled, and on_function_calls_cancelled fires. Returns whether there was one.
  Awaitable<bool> cancel_function_call(const std::string& tool_call_id, const std::string& reason = "cancelled");
  /// Cancels every call in flight, whether or not it survives interruptions.
  Awaitable<std::vector<FunctionCallFromLLM>> cancel_function_calls(const std::string& reason = "cancelled");

  /// Summarizes the older messages of `frame.context`. Returns the summary text and the
  /// index of the last message it covers. Throws when there is nothing to summarize or
  /// the LLM returns nothing.
  Awaitable<std::pair<std::string, int>> generate_summary(const LLMContextSummaryRequestFrame& frame);

  /// Runs the function calls an LLM response asked for.
  Awaitable<void> run_function_calls(std::vector<FunctionCallFromLLM> function_calls);

  /// One-shot inference outside the pipeline (e.g. for summaries). Returns the
  /// response text. The default throws.
  virtual Awaitable<std::optional<std::string>> run_inference(const LLMContext& context, InferenceOptions options = {});

  /// One-shot, non-streaming inference whose response follows `options.response_schema`, outside the
  /// pipeline. Returns the parsed JSON with the token usage and the response headers. It does not
  /// touch the pipeline, so several calls may run at once on one service. Throws HttpError for a
  /// non-2xx response, and std::runtime_error when the response has no text, is not JSON, or the call
  /// times out. The default throws std::logic_error.
  virtual Awaitable<StructuredInferenceResult> run_structured_inference(const LLMContext& context,
                                                                         InferenceOptions options);

  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  /// Passes the frame through the extensions' `filter_push_frame`, closest first, then pushes what is left.
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;
  Awaitable<void> cleanup() override;

 protected:
  /// Runs inference on the context and pushes the response.
  virtual Awaitable<void> process_context(LLMContextPtr context) = 0;
  /// Also applies `system_instruction` (a string replaces it, null removes it), from the next inference on. It is not
  /// kept in `settings()`, which providers may send as request parameters.
  Awaitable<boost::json::object> update_settings(boost::json::object delta) override;
  bool is_own_settings_frame(const FramePtr& frame) const override { return is<LLMUpdateSettingsFrame>(frame); }

  /// Whether this service reports time to first answer token: speech-to-speech services answer in audio, which
  /// has no answer token to measure to.
  bool reports_ttfat();
  /// Pushes response text as an LLMTextFrame, first recording the time to its first token.
  Awaitable<void> push_llm_text(const std::string& text);
  /// `system_override` replaces the service's system instruction when set.
  /// Also brings the extensions' built-in tools up to date, and offers them with the context's tools.
  LLMInvocationParams invocation_params(const LLMContext& context,
                                        const std::optional<std::string>& system_override = std::nullopt);
  /// A copy of `context` for one request, with each `file_url` the provider cannot read (or reach) replaced by the
  /// file's bytes inline. The context itself is not changed. Throws FileResolverError.
  Awaitable<LLMContext> resolve_files(const LLMContext& context);

  LLMServiceOptions options_;

 private:
  std::optional<bool> reports_ttfat_;
  struct RegistryItem {
    std::string function_name;
    FunctionCallHandler handler;
    bool cancel_on_interruption = true;
    std::optional<double> timeout_secs;
    bool from_context = false;  ///< Registered from the context's tools.
    bool cancellable_by_llm = false;
  };
  struct RunnerItem {
    RegistryItem item;
    FunctionCallFromLLM call;
    std::optional<std::string> group_id;
    bool settled = false;
  };

  Awaitable<void> handle_context_frame(std::shared_ptr<LLMContextFrame> frame);
  /// Pushes through the extensions from `first` on, then out of the service.
  Awaitable<void> push_filtered(size_t first, FramePtr frame, FrameDirection direction);
  Awaitable<void> push_out(FramePtr frame, FrameDirection direction);
  Awaitable<void> handle_user_turn_response_cancel();
  void handle_tts_metadata(const TTSMetadataFrame& frame);
  std::optional<std::string> composed_system_instruction() const;
  Awaitable<void> generate_summary_task(std::shared_ptr<LLMContextSummaryRequestFrame> frame);
  void sync_registered_tool_handlers(const std::shared_ptr<ToolsSchema>& tools);
  void sync_extension_tools();
  Awaitable<void> run_function_call(std::shared_ptr<RunnerItem> runner);
  Awaitable<void> sequential_runner_handler();
  Awaitable<std::vector<FunctionCallFromLLM>> cancel_function_call_tasks(
      const std::function<bool(const RunnerItem&)>& predicate, const std::string& reason, bool run_llm);
  Awaitable<void> broadcast_function_call_cancelled(const RunnerItem& runner, bool run_llm);
  Awaitable<void> timeout_function_call(std::shared_ptr<RunnerItem> runner);

  std::unique_ptr<BaseLLMAdapter> adapter_;
  /// Ordered by `order()`, closest to the service first.
  std::vector<std::shared_ptr<LLMExtension>> extensions_;
  /// Holds the response of a speculative inference until its turn is confirmed.
  SpeculationGate speculation_gate_;
  /// The instruction teaching the expression tags the TTS service performs and how to read perception, once
  /// known; rebuilt from the three below when any changes.
  std::optional<std::string> expression_instruction_;
  std::optional<ExpressionCapabilities> tts_expression_;
  std::optional<PerceptionCapabilities> perception_;
  /// A processor after the LLM writes the tags, so the LLM is taught none.
  bool tagged_after_llm_ = false;
  void rebuild_expression_instruction();
  std::optional<bool> skip_tts_;
  std::map<std::string, RegistryItem> functions_;
  /// The extensions' built-in tools, by name; each is also registered in `functions_`.
  std::map<std::string, FunctionSchema> builtin_tools_;
  std::map<std::string, std::pair<Task, std::shared_ptr<RunnerItem>>> function_call_tasks_;
  Queue<std::shared_ptr<RunnerItem>> sequential_queue_;
  Task sequential_runner_task_;
  Task context_task_;
  Task summary_task_;
  /// Result callbacks hold a weak reference: once cleanup() or the destructor drops it, a callback a
  /// handler kept does nothing instead of touching a stopped or destroyed service.
  std::shared_ptr<char> callbacks_alive_ = std::make_shared<char>();
};

}  // namespace pipecat
