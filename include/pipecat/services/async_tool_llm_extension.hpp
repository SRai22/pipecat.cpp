// The LLM extension that teaches the model about its asynchronous tools and lets it cancel them.
#pragma once

#include <set>

#include "pipecat/services/llm_extension.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Guidance on the cancel tools, composed into the system instruction while one is advertised.
extern const char* const ASYNC_TOOL_CANCELLATION_INSTRUCTIONS;
inline constexpr const char* CANCEL_TOOL_PREFIX = "cancel_";

/// Name of the tool that cancels calls of `function_name` (`cancel_<name>`).
std::string cancel_tool_name(const std::string& function_name);

/// An asynchronous tool (`cancel_on_interruption = false`) keeps running after the model has replied,
/// and its result arrives later. While any is registered the extension adds the guidance on such tools
/// to the system instruction. A tool registered with `cancellable_by_llm` gets a built-in `cancel_<name>`
/// tool, with the guidance on cancelling, so the model can drop work whose result is no longer wanted.
///
/// Every `LLMService` has one from construction; it contributes nothing until a tool calls for it.
class AsyncToolLLMExtension : public LLMExtension {
 public:
  AsyncToolLLMExtension() { order_ = 1; }

  std::optional<std::string> system_instruction() const override;
  std::vector<FunctionSchema> builtin_tools(const std::map<std::string, RegisteredTool>& registered) override;

 private:
  Awaitable<void> cancel(FunctionCallParams& params);

  bool has_async_tools_ = false;
  std::set<std::string> cancel_tool_names_;
  std::set<std::string> warned_collisions_;
};

}  // namespace pipecat
