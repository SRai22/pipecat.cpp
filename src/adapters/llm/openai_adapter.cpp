#include <stdexcept>

#include "pipecat/adapters/llm/base_llm_adapter.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

std::string str_at(const json::object& o, std::string_view key) {
  auto* v = o.if_contains(key);
  return v && v->is_string() ? std::string(v->as_string()) : std::string();
}

bool is_provider_url(const std::string& url, const std::string& mime) {
  return mime.rfind("image/", 0) == 0 && (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0);
}

/// Rewrites `file_base64` and `file_url` content items as Chat Completions content.
json::value with_provider_files(const json::value& message) {
  if (!message.is_object()) return message;
  auto* content = message.as_object().if_contains("content");
  if (!content || !content->is_array()) return message;
  json::array out;
  for (auto& item : content->as_array()) {
    auto type = item.is_object() ? str_at(item.as_object(), "type") : std::string();
    if (type != "file_base64" && type != "file_url") {
      out.push_back(item);
      continue;
    }
    const auto& f = item.as_object().at("file").as_object();
    auto mime = str_at(f, "mime_type");
    bool is_image = mime.rfind("image/", 0) == 0;
    if (type == "file_base64") {
      auto data = str_at(f, "file_data");
      if (is_image)
        out.push_back(json::object{{"type", "image_url"}, {"image_url", json::object{{"url", data}}}});
      else if (mime == "application/pdf")
        out.push_back(json::object{{"type", "file"},
                                   {"file", json::object{{"filename", str_at(f, "filename")}, {"file_data", data}}}});
      else
        throw std::runtime_error("Unsupported 'file' MIME type for OpenAI: " + mime);
    } else {
      // Only image URLs are fetched by the provider; the service inlines the others before this.
      auto url = str_at(f, "url");
      if (is_provider_url(url, mime))
        out.push_back(json::object{{"type", "image_url"}, {"image_url", json::object{{"url", url}}}});
      else
        throw std::runtime_error("OpenAI cannot read the file URL " + url + ": only http(s) image URLs are passed on");
    }
  }
  auto copy = message.as_object();
  copy["content"] = std::move(out);
  return copy;
}

}  // namespace

bool OpenAILLMAdapter::supports_file_url(const std::string& url, const std::string& mime_type) const {
  return is_provider_url(url, mime_type);
}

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
      params.messages.push_back(with_provider_files(m));
    }
  }
  if (context.tools()) params.tools = to_provider_tools_format(*context.tools());
  params.tool_choice = context.tool_choice();
  params.system_instruction = system_instruction;
  return params;
}

}  // namespace pipecat
