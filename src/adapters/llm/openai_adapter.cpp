#include "pipecat/adapters/llm/base_llm_adapter.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

json::array OpenAILLMAdapter::to_provider_tools_format(const ToolsSchema& tools) const {
  json::array out;
  for (auto& t : tools.standard_tools()) out.push_back(json::object{{"type", "function"}, {"function", t.to_default_dict()}});
  if (auto it = tools.custom_tools().find(AdapterType::OpenAI); it != tools.custom_tools().end())
    for (auto& t : it->second) out.push_back(t);
  return out;
}

LLMInvocationParams OpenAILLMAdapter::get_llm_invocation_params(
    const LLMContext& context, const std::optional<std::string>& system_instruction) const {
  LLMInvocationParams params;
  if (system_instruction) params.messages.push_back(json::object{{"role", "system"}, {"content", *system_instruction}});
  for (auto& m : context.get_messages(id_for_llm_specific_messages())) {
    if (m.is_object() && is_llm_specific_message(m.as_object())) {
      params.messages.push_back(m.as_object().at("llm_specific").as_object().at("message"));
    } else {
      params.messages.push_back(m);
    }
  }
  if (context.tools()) params.tools = to_provider_tools_format(*context.tools());
  params.tool_choice = context.tool_choice();
  params.system_instruction = system_instruction;
  return params;
}

}  // namespace pipecat
