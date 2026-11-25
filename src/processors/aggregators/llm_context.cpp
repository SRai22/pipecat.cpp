#include "pipecat/processors/aggregators/llm_context.hpp"

#include "pipecat/utils/logger.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

json::object FunctionSchema::to_default_dict() const {
  json::array req;
  for (auto& r : required) req.push_back(json::string(r));
  return {{"name", name},
          {"description", description},
          {"parameters", json::object{{"type", "object"}, {"properties", properties}, {"required", req}}}};
}

std::vector<std::string> ToolsSchema::names() const {
  std::vector<std::string> out;
  for (auto& t : standard_tools_) out.push_back(t.name);
  return out;
}

LLMContextMessage make_llm_specific_message(const std::string& llm, json::value message) {
  return {{"llm_specific", json::object{{"llm", llm}, {"message", std::move(message)}}}};
}

bool is_llm_specific_message(const LLMContextMessage& m) { return m.contains("llm_specific"); }

std::string llm_specific_message_llm(const LLMContextMessage& m) {
  auto* s = m.if_contains("llm_specific");
  if (!s || !s->is_object()) return {};
  auto* llm = s->as_object().if_contains("llm");
  return llm && llm->is_string() ? std::string(llm->as_string()) : std::string();
}

std::string standard_message_text(const LLMContextMessage& m) {
  if (is_llm_specific_message(m)) return {};
  auto* content = m.if_contains("content");
  if (!content) return {};
  if (content->is_string()) return std::string(content->as_string());
  if (!content->is_array()) return {};
  std::vector<std::string> texts;
  for (auto& part : content->as_array()) {
    if (!part.is_object()) continue;
    auto& p = part.as_object();
    auto* type = p.if_contains("type");
    auto* text = p.if_contains("text");
    if (type && type->is_string() && type->as_string() == "text" && text && text->is_string() &&
        !text->as_string().empty())
      texts.emplace_back(text->as_string());
  }
  std::string out;
  for (size_t i = 0; i < texts.size(); ++i) out += (i ? " " : "") + texts[i];
  return out;
}

LLMContext::LLMContext(json::array messages, std::shared_ptr<ToolsSchema> tools, json::value tool_choice)
    : messages_(std::move(messages)), tools_(std::move(tools)), tool_choice_(std::move(tool_choice)) {}

namespace {

json::value truncate_value(const json::value& v) {
  if (v.is_string()) {
    auto& s = v.as_string();
    if (s.size() > 100) return json::string(std::string(s.subview(0, 100)) + "...");
    return v;
  }
  if (v.is_array()) {
    json::array out;
    for (auto& e : v.as_array()) out.push_back(truncate_value(e));
    return out;
  }
  if (v.is_object()) {
    json::object out;
    for (auto& [k, e] : v.as_object()) out[k] = truncate_value(e);
    return out;
  }
  return v;
}

}  // namespace

json::array LLMContext::get_messages(const std::optional<std::string>& filter, bool truncate_large_values) const {
  json::array out;
  size_t filtered = 0;
  for (auto& m : messages_) {
    if (filter && m.is_object() && is_llm_specific_message(m.as_object()) &&
        llm_specific_message_llm(m.as_object()) != *filter) {
      ++filtered;
      continue;
    }
    out.push_back(truncate_large_values ? truncate_value(m) : m);
  }
  if (filtered) logger::error("Attempted to use incompatible LLMSpecificMessages with LLM '{}'.", *filter);
  return out;
}

void LLMContext::add_message(LLMContextMessage message) { messages_.push_back(std::move(message)); }

void LLMContext::add_messages(const json::array& messages) {
  for (auto& m : messages) messages_.push_back(m);
}

void LLMContext::set_messages(json::array messages) { messages_ = std::move(messages); }

void LLMContext::transform_messages(const std::function<json::array(const json::array&)>& transform) {
  messages_ = transform(messages_);
}

LLMContextMessage LLMContext::create_image_message(const std::string& image, const std::string& mime_type,
                                                   const std::optional<std::string>& text, const std::string& role) {
  auto url = "data:" + mime_type + ";base64," + base64_encode(image);
  return create_image_url_message(url, text, role);
}

LLMContextMessage LLMContext::create_image_url_message(const std::string& url, const std::optional<std::string>& text,
                                                       const std::string& role) {
  json::array content;
  if (text) content.push_back(json::object{{"type", "text"}, {"text", *text}});
  content.push_back(json::object{{"type", "image_url"}, {"image_url", json::object{{"url", url}}}});
  return {{"role", role}, {"content", content}};
}

LLMContextMessage LLMContext::create_file_message(const std::string& type, const std::string& format,
                                                  const std::string& file, const std::optional<std::string>& name,
                                                  const std::optional<std::string>& text, const std::string& role) {
  json::array content;
  if (text && !text->empty()) content.push_back(json::object{{"type", "text"}, {"text", *text}});
  auto filename = name.value_or("");
  if (type == "url")
    content.push_back(json::object{
        {"type", "file_url"}, {"file", json::object{{"url", file}, {"filename", filename}, {"mime_type", format}}}});
  else
    content.push_back(json::object{
        {"type", "file_base64"},
        {"file", json::object{{"file_data", file}, {"filename", filename}, {"mime_type", format}}}});
  return {{"role", role}, {"content", content}};
}

}  // namespace pipecat
