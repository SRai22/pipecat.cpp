#include "pipecat/services/anthropic/llm.hpp"

#include <algorithm>
#include <stdexcept>

#include "pipecat/utils/network.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

std::string str_at(const json::object& o, std::string_view key) {
  auto* v = o.if_contains(key);
  return v && v->is_string() ? std::string(v->as_string()) : std::string();
}

bool is_web_url(const std::string& url) { return starts_with(url, "http://") || starts_with(url, "https://"); }

/// OpenAI content (string or parts) as Messages API content blocks.
json::array to_content_blocks(const json::value& content) {
  json::array blocks;
  if (content.is_string()) {
    if (!content.as_string().empty()) blocks.push_back(json::object{{"type", "text"}, {"text", content.as_string()}});
    return blocks;
  }
  if (!content.is_array()) return blocks;
  for (auto& p : content.as_array()) {
    if (!p.is_object()) continue;
    auto& part = p.as_object();
    auto type = str_at(part, "type");
    if (type == "text") {
      blocks.push_back(json::object{{"type", "text"}, {"text", str_at(part, "text")}});
    } else if (type == "image_url") {
      auto url = str_at(part.at("image_url").as_object(), "url");
      // data:<mime>;base64,<data>
      if (starts_with(url, "data:")) {
        auto semi = url.find(';');
        auto comma = url.find(',');
        blocks.push_back(json::object{
            {"type", "image"},
            {"source", json::object{{"type", "base64"},
                                    {"media_type", url.substr(5, semi - 5)},
                                    {"data", url.substr(comma + 1)}}}});
      } else {
        blocks.push_back(json::object{{"type", "image"}, {"source", json::object{{"type", "url"}, {"url", url}}}});
      }
    } else if (type == "file_base64" || type == "file_url") {
      const auto& f = part.at("file").as_object();
      auto mime = str_at(f, "mime_type");
      bool image = starts_with(mime, "image/");
      if (!image && mime != "application/pdf") throw std::runtime_error("Unsupported 'file' MIME type: " + mime);
      auto block_type = image ? "image" : "document";
      if (type == "file_base64") {
        auto data = str_at(f, "file_data");
        blocks.push_back(json::object{
            {"type", block_type},
            {"source", json::object{{"type", "base64"}, {"media_type", mime}, {"data", data.substr(data.find(',') + 1)}}}});
      } else {
        // The provider fetches http(s) images and PDFs itself; the service inlines other URLs before this.
        auto url = str_at(f, "url");
        if (!is_web_url(url))
          throw std::runtime_error("Anthropic cannot read the file URL " + url + ": only http(s) URLs are passed on");
        blocks.push_back(json::object{{"type", block_type}, {"source", json::object{{"type", "url"}, {"url", url}}}});
      }
    } else {
      blocks.push_back(part);  // Already in Messages API form.
    }
  }
  // A single image or document goes before the text, as Anthropic recommends.
  auto is_media = [](const json::value& b) {
    auto t = str_at(b.as_object(), "type");
    return t == "image" || t == "document";
  };
  auto media = std::count_if(blocks.begin(), blocks.end(), is_media);
  auto text = std::find_if(blocks.begin(), blocks.end(), [](auto& b) { return str_at(b.as_object(), "type") == "text"; });
  if (media == 1 && text != blocks.end()) {
    auto m = std::find_if(blocks.begin(), blocks.end(), is_media);
    if (m > text) std::rotate(text, m, m + 1);
  }
  return blocks;
}

/// Appends a message, merging into the previous one when the role repeats
/// (parallel tool results must share one user message).
void append_message(json::array& messages, const std::string& role, json::array blocks) {
  if (blocks.empty()) return;
  if (!messages.empty()) {
    auto& last = messages.back().as_object();
    if (str_at(last, "role") == role) {
      auto& content = last["content"].as_array();
      for (auto& b : blocks) content.push_back(std::move(b));
      return;
    }
  }
  messages.push_back(json::object{{"role", role}, {"content", std::move(blocks)}});
}

}  // namespace

void AnthropicLLMAdapter::store_thinking(const std::vector<std::string>& tool_call_ids, json::array thinking_blocks) {
  if (tool_call_ids.empty() || thinking_blocks.empty()) return;
  // Stored with the first call of the response, which leads its tool_use blocks.
  thinking_by_tool_call_[tool_call_ids.front()] = std::move(thinking_blocks);
}

bool AnthropicLLMAdapter::supports_file_url(const std::string& url, const std::string& mime_type) const {
  return is_web_url(url) && (starts_with(mime_type, "image/") || mime_type == "application/pdf");
}

json::array AnthropicLLMAdapter::to_provider_tools_format(const ToolsSchema& tools) const {
  json::array out;
  for (auto& t : tools.standard_tools()) {
    json::array required;
    for (auto& r : t.required) required.push_back(json::string(r));
    out.push_back(json::object{
        {"name", t.name},
        {"description", t.description},
        {"input_schema", json::object{{"type", "object"}, {"properties", t.properties}, {"required", required}}},
        // Stream tool inputs as generated; the service validates the parsed JSON.
        {"eager_input_streaming", true}});
  }
  if (auto it = tools.custom_tools().find(AdapterType::Anthropic); it != tools.custom_tools().end())
    for (auto& t : it->second) out.push_back(t);
  return out;
}

LLMInvocationParams AnthropicLLMAdapter::get_llm_invocation_params(
    const LLMContext& context, const std::optional<std::string>& system_instruction) const {
  LLMInvocationParams params;
  std::string system = system_instruction.value_or("");
  for (auto& mv : context.get_messages(id_for_llm_specific_messages())) {
    if (!mv.is_object()) continue;
    auto& m = mv.as_object();
    if (is_llm_specific_message(m)) {
      params.messages.push_back(m.at("llm_specific").as_object().at("message"));
      continue;
    }
    auto role = str_at(m, "role");
    if (role == "system" || role == "developer") {
      auto text = standard_message_text(m);
      if (!text.empty()) system += (system.empty() ? "" : "\n\n") + text;
    } else if (role == "user") {
      append_message(params.messages, "user", to_content_blocks(m.contains("content") ? m.at("content") : json::value()));
    } else if (role == "assistant") {
      json::array blocks;
      if (auto* calls = m.if_contains("tool_calls"); calls && calls->is_array() && !calls->as_array().empty()) {
        auto first_id = str_at(calls->as_array()[0].as_object(), "id");
        if (auto it = thinking_by_tool_call_.find(first_id); it != thinking_by_tool_call_.end())
          for (auto& b : it->second) blocks.push_back(b);
      }
      for (auto& b : to_content_blocks(m.contains("content") ? m.at("content") : json::value())) blocks.push_back(b);
      if (auto* calls = m.if_contains("tool_calls"); calls && calls->is_array()) {
        for (auto& cv : calls->as_array()) {
          auto& call = cv.as_object();
          auto& fn = call.at("function").as_object();
          boost::system::error_code ec;
          auto input = json::parse(str_at(fn, "arguments"), ec);
          blocks.push_back(json::object{{"type", "tool_use"},
                                        {"id", str_at(call, "id")},
                                        {"name", str_at(fn, "name")},
                                        {"input", ec || !input.is_object() ? json::object{} : input.as_object()}});
        }
      }
      append_message(params.messages, "assistant", std::move(blocks));
    } else if (role == "tool") {
      auto content = m.contains("content") ? m.at("content") : json::value("");
      append_message(params.messages, "user",
                     json::array{json::object{{"type", "tool_result"},
                                              {"tool_use_id", str_at(m, "tool_call_id")},
                                              {"content", content.is_string() ? content : json::value(json::serialize(content))}}});
    }
  }
  if (!system.empty()) params.system_instruction = system;
  if (context.tools()) params.tools = to_provider_tools_format(*context.tools());
  params.tool_choice = context.tool_choice();
  return params;
}

AnthropicLLMService::AnthropicLLMService(AnthropicLLMOptions options)
    : LLMService(json::object{{"model", options.model}}, options.llm, std::make_unique<AnthropicLLMAdapter>(),
                 "AnthropicLLMService"),
      anthropic_(std::move(options)) {}

std::vector<std::pair<std::string, std::string>> AnthropicLLMService::request_headers() const {
  std::vector<std::pair<std::string, std::string>> h{{"x-api-key", anthropic_.api_key},
                                                     {"anthropic-version", anthropic_.api_version},
                                                     {"Content-Type", "application/json"}};
  if (anthropic_.enable_fallbacks) h.emplace_back("anthropic-beta", "server-side-fallback-2026-07-01");
  return h;
}

json::object AnthropicLLMService::build_request(const LLMContext& context, bool stream,
                                                const InferenceOptions& overrides) {
  auto inv = invocation_params(context, overrides.system_instruction);
  json::object req = anthropic_.settings;
  req["model"] = setting_string("model", anthropic_.model);
  req["max_tokens"] = overrides.max_tokens.value_or(anthropic_.max_tokens);
  req["stream"] = stream;
  req["messages"] = std::move(inv.messages);
  if (inv.system_instruction) req["system"] = *inv.system_instruction;
  if (!inv.tools.empty()) req["tools"] = std::move(inv.tools);
  if (inv.tool_choice.is_string()) {
    auto choice = inv.tool_choice.as_string();
    if (choice == "none") {
      req["tool_choice"] = json::object{{"type", "none"}};
    } else if (choice == "required") {
      // Forced tool use isn't supported by current models; steer with the prompt instead.
      logger::warning("{}: tool_choice 'required' is not supported, using 'auto'", name());
    }
  }
  if (anthropic_.effort) {
    auto& oc = req["output_config"];
    if (!oc.is_object()) oc = json::object();
    oc.as_object()["effort"] = *anthropic_.effort;
  }
  if (anthropic_.enable_fallbacks) req["fallbacks"] = "default";
  // Sampling parameters are rejected by API version 2026-10-21.
  for (auto key : {"temperature", "top_p", "top_k"}) req.erase(key);
  return req;
}

Awaitable<void> AnthropicLLMService::process_context(LLMContextPtr context) {
  co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
  co_await start_processing_metrics();
  co_await start_ttfb_metrics();

  struct Block {
    json::object start;
    std::string text;      // text / thinking
    std::string json;      // tool_use partial input
    std::string signature; // thinking
  };
  std::map<int64_t, Block> blocks;
  LLMTokenUsage usage;
  std::string stop_reason;
  std::optional<std::string> api_error;
  SSEParser sse;
  std::exception_ptr error;

  try {
    auto resolved = co_await resolve_files(*context);
    co_await HttpClient::stream(
        "POST", anthropic_.base_url + "/messages", request_headers(), json::serialize(build_request(resolved, true)),
        [&](std::string_view data) -> Awaitable<void> {
          for (auto& ev : sse.feed(data)) {
            boost::system::error_code ec;
            auto v = json::parse(ev.data, ec);
            if (ec || !v.is_object()) continue;
            auto& e = v.as_object();
            auto type = str_at(e, "type");
            if (type == "message_start") {
              auto& u = e.at("message").as_object().at("usage").as_object();
              if (auto* it = u.if_contains("input_tokens"); it && it->is_int64()) usage.prompt_tokens = it->as_int64();
              if (auto* cr = u.if_contains("cache_read_input_tokens"); cr && cr->is_int64())
                usage.cache_read_input_tokens = cr->as_int64();
            } else if (type == "content_block_start") {
              co_await stop_ttfb_metrics();
              blocks[e.at("index").as_int64()].start = e.at("content_block").as_object();
              // A turn that only calls tools produces no answer text, so the call ends TTFAT.
              if (str_at(blocks[e.at("index").as_int64()].start, "type") == "tool_use" && reports_ttfat())
                co_await stop_ttfat_metrics();
            } else if (type == "content_block_delta") {
              auto& b = blocks[e.at("index").as_int64()];
              auto& d = e.at("delta").as_object();
              auto dtype = str_at(d, "type");
              if (dtype == "text_delta") {
                auto text = str_at(d, "text");
                b.text += text;
                if (!text.empty()) co_await push_llm_text(text);
              } else if (dtype == "input_json_delta") {
                b.json += str_at(d, "partial_json");
              } else if (dtype == "thinking_delta") {
                b.text += str_at(d, "thinking");
              } else if (dtype == "signature_delta") {
                b.signature += str_at(d, "signature");
              }
            } else if (type == "message_delta") {
              if (auto* d = e.at("delta").as_object().if_contains("stop_reason"); d && d->is_string())
                stop_reason = std::string(d->as_string());
              if (auto* u = e.if_contains("usage"); u && u->is_object())
                if (auto* ot = u->as_object().if_contains("output_tokens"); ot && ot->is_int64())
                  usage.completion_tokens = ot->as_int64();
            } else if (type == "error") {
              api_error = json::serialize(e.at("error"));
            }
          }
        },
        Seconds(30), Seconds(anthropic_.stream_idle_timeout_secs));
  } catch (...) {
    error = std::current_exception();
  }
  if (error && is_cancellation(error)) std::rethrow_exception(error);
  usage.total_tokens = usage.prompt_tokens + usage.completion_tokens;
  if (usage.total_tokens > 0) co_await start_llm_usage_metrics(usage);

  if (error) {
    co_await push_error("LLM completion error: " + exception_message(error), error);
  } else if (api_error) {
    co_await push_error("Anthropic error: " + *api_error);
  } else if (stop_reason == "refusal") {
    co_await push_error("Anthropic declined the request (refusal)", nullptr, false, ErrorCategory::InvalidRequest);
  } else if (stop_reason == "max_tokens") {
    // A cut-off tool input can't be trusted.
    logger::warning("{}: response hit max_tokens; tool calls (if any) are not run", name());
  } else {
    std::vector<FunctionCallFromLLM> calls;
    std::vector<std::string> ids;
    json::array thinking;
    for (auto& [_, b] : blocks) {
      auto btype = str_at(b.start, "type");
      if (btype == "thinking" || btype == "redacted_thinking") {
        json::object t = b.start;
        if (btype == "thinking") {
          t["thinking"] = b.text;
          t["signature"] = b.signature;
        }
        thinking.push_back(std::move(t));
      } else if (btype == "tool_use") {
        boost::system::error_code ec;
        auto input = json::parse(b.json.empty() ? "{}" : b.json, ec);
        if (ec || !input.is_object()) {
          logger::warning("{}: Failed to parse function call arguments: {}", name(), b.json);
          continue;
        }
        calls.push_back({str_at(b.start, "name"), str_at(b.start, "id"), input.as_object(), context});
        ids.push_back(str_at(b.start, "id"));
      }
    }
    adapter().store_thinking(ids, std::move(thinking));
    co_await run_function_calls(std::move(calls));
  }

  co_await stop_processing_metrics();
  co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
}

Awaitable<std::optional<std::string>> AnthropicLLMService::run_inference(const LLMContext& context,
                                                                         InferenceOptions options) {
  auto resolved = co_await resolve_files(context);
  auto res = co_await HttpClient::request("POST", anthropic_.base_url + "/messages", request_headers(),
                                          json::serialize(build_request(resolved, false, options)),
                                          Seconds(options.timeout_secs.value_or(DEFAULT_INFERENCE_TIMEOUT_SECS)));
  auto v = json::parse(res.body).as_object();
  if (str_at(v, "stop_reason") == "refusal") co_return std::nullopt;
  std::string text;
  for (auto& b : v.at("content").as_array())
    if (str_at(b.as_object(), "type") == "text") text += str_at(b.as_object(), "text");
  co_return text;
}

}  // namespace pipecat
