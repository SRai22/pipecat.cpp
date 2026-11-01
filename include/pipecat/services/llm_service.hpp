// Base class for LLM services, with function calling.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/adapters/llm/base_llm_adapter.hpp"
#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/services/ai_service.hpp"

namespace pipecat {

class LLMService;

using FunctionCallResultCallback =
    std::function<Awaitable<void>(boost::json::value result, std::optional<FunctionCallResultProperties> properties)>;

/// What a function call handler receives.
struct FunctionCallParams {
  std::string function_name;
  std::string tool_call_id;
  boost::json::object arguments;
  LLMService* llm = nullptr;
  LLMContextPtr context;
  PipelineWorker* pipeline_worker = nullptr;
  /// Report the result. Call it once (or, for async calls, with is_final=false
  /// for intermediate results first).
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

  /// Registers a handler for `function_name` ("" handles every function
  /// without its own handler).
  void register_function(const std::string& function_name, FunctionCallHandler handler,
                         bool cancel_on_interruption = true, std::optional<double> timeout_secs = std::nullopt);
  void unregister_function(const std::string& function_name);
  bool has_function(const std::string& function_name) const;

  /// Runs the function calls an LLM response asked for.
  Awaitable<void> run_function_calls(std::vector<FunctionCallFromLLM> function_calls);

  /// One-shot inference outside the pipeline (e.g. for summaries). Returns the
  /// response text. The default throws.
  virtual Awaitable<std::optional<std::string>> run_inference(const LLMContext& context);

  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;
  Awaitable<void> cleanup() override;

 protected:
  /// Runs inference on the context and pushes the response.
  virtual Awaitable<void> process_context(LLMContextPtr context) = 0;
  bool is_own_settings_frame(const FramePtr& frame) const override { return is<LLMUpdateSettingsFrame>(frame); }

  /// Pushes response text as an LLMTextFrame.
  Awaitable<void> push_llm_text(const std::string& text);
  LLMInvocationParams invocation_params(const LLMContext& context) const;

  LLMServiceOptions options_;

 private:
  struct RegistryItem {
    std::string function_name;
    FunctionCallHandler handler;
    bool cancel_on_interruption = true;
    std::optional<double> timeout_secs;
    bool from_context = false;  ///< Registered from the context's tools.
  };
  struct RunnerItem {
    RegistryItem item;
    FunctionCallFromLLM call;
    std::optional<std::string> group_id;
    bool settled = false;
  };

  Awaitable<void> handle_context_frame(std::shared_ptr<LLMContextFrame> frame);
  void sync_registered_tool_handlers(const std::shared_ptr<ToolsSchema>& tools);
  Awaitable<void> run_function_call(std::shared_ptr<RunnerItem> runner);
  Awaitable<void> sequential_runner_handler();
  Awaitable<std::vector<FunctionCallFromLLM>> cancel_function_call_tasks(
      const std::function<bool(const RunnerItem&)>& predicate, const std::string& reason, bool run_llm);
  Awaitable<void> broadcast_function_call_cancelled(const RunnerItem& runner, bool run_llm);
  Awaitable<void> timeout_function_call(std::shared_ptr<RunnerItem> runner);

  std::unique_ptr<BaseLLMAdapter> adapter_;
  std::optional<bool> skip_tts_;
  std::map<std::string, RegistryItem> functions_;
  std::map<std::string, std::pair<Task, std::shared_ptr<RunnerItem>>> function_call_tasks_;
  Queue<std::shared_ptr<RunnerItem>> sequential_queue_;
  Task sequential_runner_task_;
  Task context_task_;
};

}  // namespace pipecat
