// Provider-agnostic tool definitions.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct FunctionCallParams;
using FunctionCallHandler = std::function<Awaitable<void>(FunctionCallParams&)>;

/// A function the LLM may call, described in JSON Schema terms.
struct FunctionSchema {
  std::string name;
  std::string description;
  boost::json::object properties;
  std::vector<std::string> required;
  /// Registered with the LLM service automatically when set.
  FunctionCallHandler handler;
  /// Whether an interruption cancels the call while it runs.
  bool cancel_on_interruption = true;
  /// Whether the LLM may cancel a running call, through a `cancel_<name>` tool advertised beside this
  /// one. Only meaningful with `cancel_on_interruption = false`.
  bool cancellable_by_llm = false;
  std::optional<double> timeout_secs;

  /// {"name", "description", "parameters": {"type": "object", "properties", "required"}}
  boost::json::object to_default_dict() const;
};

/// Which provider a set of custom tools targets.
enum class AdapterType { OpenAI, Anthropic, Gemini, Bedrock, Shim };

/// The tools offered to an LLM: standard function schemas, plus custom tools
/// in a provider's own format.
class ToolsSchema {
 public:
  explicit ToolsSchema(std::vector<FunctionSchema> standard_tools = {},
                       std::map<AdapterType, boost::json::array> custom_tools = {})
      : standard_tools_(std::move(standard_tools)), custom_tools_(std::move(custom_tools)) {}

  const std::vector<FunctionSchema>& standard_tools() const { return standard_tools_; }
  const std::map<AdapterType, boost::json::array>& custom_tools() const { return custom_tools_; }
  void set_custom_tools(std::map<AdapterType, boost::json::array> value) { custom_tools_ = std::move(value); }
  std::vector<std::string> names() const;

 private:
  std::vector<FunctionSchema> standard_tools_;
  std::map<AdapterType, boost::json::array> custom_tools_;
};

}  // namespace pipecat
