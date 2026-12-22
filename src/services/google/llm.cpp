#include "pipecat/services/google/llm.hpp"

#include <atomic>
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

/// Trims a JSON schema to the OpenAPI subset Gemini accepts: drops
/// `additionalProperties` and `x-` extensions, turns a union `type` into `anyOf`
/// and drops enums holding non-strings.
json::value adapt_schema(const json::value& v) {
  if (v.is_array()) {
    json::array out;
    for (auto& i : v.as_array()) out.push_back(adapt_schema(i));
    return out;
  }
  if (!v.is_object()) return v;
  json::object out;
  for (auto& [key, value] : v.as_object()) {
    if (key == "additionalProperties" || key.starts_with("x-")) continue;
    if (key == "properties" && value.is_object()) {
      json::object props;  // Keys are parameter names, not schema keywords.
      for (auto& [name, prop] : value.as_object()) props[name] = adapt_schema(prop);
      out[key] = std::move(props);
    } else if (key == "type" && value.is_array()) {
      json::array any;
      for (auto& t : value.as_array()) any.push_back(json::object{{"type", t}});
      out["anyOf"] = std::move(any);
    } else if (key == "enum" && value.is_array() &&
               !std::ranges::all_of(value.as_array(), [](const json::value& m) { return m.is_string(); })) {
      continue;
    } else {
      out[key] = adapt_schema(value);
    }
  }
  return out;
}

/// Gemini's functionResponse.response must be an object.
json::object function_response(const json::value& content) {
  json::value decoded = content;
  if (content.is_string()) {
    boost::system::error_code ec;
    auto parsed = json::parse(content.as_string(), ec);
    decoded = ec ? content : parsed;
  }
  if (decoded.is_object()) return decoded.as_object();
  return json::object{{"value", decoded}};
}

bool is_files_api_url(const std::string& url) {
  if (!starts_with(url, "https://")) return false;
  std::string host;
  try {
    host = parse_url(url).host;
  } catch (const std::invalid_argument&) {
    return false;
  }
  return host == "googleapis.com" || host.ends_with(".googleapis.com");
}

json::array to_parts(const json::value& content) {
  json::array parts;
  if (content.is_string()) {
    if (!content.as_string().empty()) parts.push_back(json::object{{"text", content.as_string()}});
    return parts;
  }
  if (!content.is_array()) return parts;
  for (auto& p : content.as_array()) {
    if (!p.is_object()) continue;
    auto& part = p.as_object();
    auto type = str_at(part, "type");
    if (type == "text") {
      parts.push_back(json::object{{"text", str_at(part, "text")}});
    } else if (type == "image_url") {
      auto url = str_at(part.at("image_url").as_object(), "url");
      if (starts_with(url, "data:")) {  // data:<mime>;base64,<data>
        auto semi = url.find(';');
        auto comma = url.find(',');
        parts.push_back(json::object{
            {"inlineData", json::object{{"mimeType", url.substr(5, semi - 5)}, {"data", url.substr(comma + 1)}}}});
      } else {
        parts.push_back(json::object{{"fileData", json::object{{"fileUri", url}}}});
      }
    } else if (type == "file_base64") {
      const auto& f = part.at("file").as_object();
      auto data = str_at(f, "file_data");
      parts.push_back(json::object{
          {"inlineData", json::object{{"mimeType", str_at(f, "mime_type")}, {"data", data.substr(data.find(',') + 1)}}}});
    } else if (type == "file_url") {
      // Only the Gemini Files API reads a URL itself; the service inlines other URLs before this.
      const auto& f = part.at("file").as_object();
      auto url = str_at(f, "url");
      if (!is_files_api_url(url)) throw std::runtime_error("Gemini cannot read the file URL " + url + ": only googleapis.com URLs are passed on");
      parts.push_back(json::object{{"fileData", json::object{{"fileUri", url}, {"mimeType", str_at(f, "mime_type")}}}});
    } else {
      parts.push_back(part);  // Already a Gemini part.
    }
  }
  return parts;
}

/// Appends a turn, merging into the previous one when the role repeats
/// (parallel tool results share one user turn).
void append_content(json::array& contents, const std::string& role, json::array parts) {
  if (parts.empty()) return;
  if (!contents.empty()) {
    auto& last = contents.back().as_object();
    if (str_at(last, "role") == role) {
      auto& existing = last["parts"].as_array();
      for (auto& p : parts) existing.push_back(std::move(p));
      return;
    }
  }
  contents.push_back(json::object{{"role", role}, {"parts", std::move(parts)}});
}

std::string new_call_id() {
  static std::atomic<uint64_t> counter{0};
  return "gemini-call-" + std::to_string(++counter);
}

}  // namespace

void GeminiLLMAdapter::store_thought_signature(const std::string& tool_call_id, std::string signature) {
  if (!tool_call_id.empty() && !signature.empty()) signature_by_tool_call_[tool_call_id] = std::move(signature);
}

bool GeminiLLMAdapter::supports_file_url(const std::string& url, const std::string&) const { return is_files_api_url(url); }

json::array GeminiLLMAdapter::to_provider_tools_format(const ToolsSchema& tools) const {
  json::array out;
  json::array declarations;
  for (auto& t : tools.standard_tools()) {
    auto decl = t.to_default_dict();
    decl["parameters"] = adapt_schema(decl.at("parameters"));
    declarations.push_back(std::move(decl));
  }
  if (!declarations.empty()) out.push_back(json::object{{"functionDeclarations", std::move(declarations)}});
  if (auto it = tools.custom_tools().find(AdapterType::Gemini); it != tools.custom_tools().end())
    for (auto& t : it->second) out.push_back(t);
  return out;
}

LLMInvocationParams GeminiLLMAdapter::get_llm_invocation_params(
    const LLMContext& context, const std::optional<std::string>& system_instruction) const {
  LLMInvocationParams params;
  std::string system = system_instruction.value_or("");
  std::map<std::string, std::string> tool_names;  // tool call id -> function name
  for (auto& mv : context.get_messages(id_for_llm_specific_messages())) {
    if (!mv.is_object()) continue;
    auto& m = mv.as_object();
    if (is_llm_specific_message(m)) {
      auto& content = m.at("llm_specific").as_object().at("message");
      if (content.is_object() && content.as_object().contains("parts"))
        append_content(params.messages, str_at(content.as_object(), "role"), content.as_object().at("parts").as_array());
      continue;
    }
    auto role = str_at(m, "role");
    if (role == "system" || role == "developer") {
      auto text = standard_message_text(m);
      if (!text.empty()) system += (system.empty() ? "" : "\n\n") + text;
    } else if (role == "user") {
      append_content(params.messages, "user", to_parts(m.contains("content") ? m.at("content") : json::value()));
    } else if (role == "assistant") {
      auto parts = to_parts(m.contains("content") ? m.at("content") : json::value());
      if (auto* calls = m.if_contains("tool_calls"); calls && calls->is_array()) {
        for (auto& cv : calls->as_array()) {
          auto& call = cv.as_object();
          auto& fn = call.at("function").as_object();
          auto id = str_at(call, "id");
          tool_names[id] = str_at(fn, "name");
          boost::system::error_code ec;
          auto args = json::parse(str_at(fn, "arguments"), ec);
          json::object part{{"functionCall", json::object{{"name", str_at(fn, "name")},
                                                          {"args", ec || !args.is_object() ? json::object{} : args.as_object()}}}};
          if (auto it = signature_by_tool_call_.find(id); it != signature_by_tool_call_.end())
            part["thoughtSignature"] = it->second;
          parts.push_back(std::move(part));
        }
      }
      append_content(params.messages, "model", std::move(parts));
    } else if (role == "tool") {
      auto id = str_at(m, "tool_call_id");
      auto content = m.contains("content") ? m.at("content") : json::value("");
      append_content(params.messages, "user",
                     json::array{json::object{{"functionResponse", json::object{{"name", tool_names[id]},
                                                                                  {"response", function_response(content)}}}}});
    }
  }
  // The API rejects a request that ends with a model turn.
  if (!params.messages.empty() && str_at(params.messages.back().as_object(), "role") == "model")
    params.messages.push_back(json::object{{"role", "user"}, {"parts", json::array{json::object{{"text", "."}}}}});
  if (!system.empty()) params.system_instruction = system;
  if (context.tools()) params.tools = to_provider_tools_format(*context.tools());
  params.tool_choice = context.tool_choice();
  return params;
}

GeminiLLMService::GeminiLLMService(GeminiLLMOptions options)
    : LLMService(json::object{{"model", options.model}}, options.llm, std::make_unique<GeminiLLMAdapter>(),
                 "GeminiLLMService"),
      gemini_(std::move(options)) {}

std::vector<std::pair<std::string, std::string>> GeminiLLMService::request_headers() const {
  return {{"x-goog-api-key", gemini_.api_key}, {"Content-Type", "application/json"}};
}

json::object GeminiLLMService::build_request(const LLMContext& context, const InferenceOptions& overrides) {
  auto inv = invocation_params(context, overrides.system_instruction);
  json::object req = gemini_.settings;
  req["contents"] = std::move(inv.messages);
  if (inv.system_instruction)
    req["systemInstruction"] = json::object{{"parts", json::array{json::object{{"text", *inv.system_instruction}}}}};
  if (!inv.tools.empty()) {
    req["tools"] = std::move(inv.tools);
    if (inv.tool_choice.is_string()) {
      auto choice = inv.tool_choice.as_string();
      const char* mode = choice == "none" ? "NONE" : choice == "required" ? "ANY" : "AUTO";
      req["toolConfig"] = json::object{{"functionCallingConfig", json::object{{"mode", mode}}}};
    }
  }
  auto& gc = req["generationConfig"];
  if (!gc.is_object()) gc = json::object();
  auto& cfg = gc.as_object();
  if (auto max = overrides.max_tokens ? overrides.max_tokens : gemini_.max_output_tokens) cfg["maxOutputTokens"] = *max;
  if (gemini_.temperature) cfg["temperature"] = *gemini_.temperature;
  if (overrides.response_schema) {
    cfg["responseMimeType"] = "application/json";
    cfg["responseJsonSchema"] = *overrides.response_schema;
  }
  json::object thinking;
  if (gemini_.thinking_level) {
    thinking["thinkingLevel"] = *gemini_.thinking_level;
  } else if (gemini_.thinking_budget) {
    thinking["thinkingBudget"] = *gemini_.thinking_budget;
  }
  if (gemini_.include_thoughts) thinking["includeThoughts"] = true;
  if (!thinking.empty()) cfg["thinkingConfig"] = std::move(thinking);
  return req;
}

Awaitable<void> GeminiLLMService::process_context(LLMContextPtr context) {
  co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
  co_await start_processing_metrics();
  co_await start_ttfb_metrics();

  LLMTokenUsage usage;
  std::string finish_reason;
  std::optional<std::string> api_error;
  std::vector<FunctionCallFromLLM> calls;
  SSEParser sse;
  std::exception_ptr error;
  auto url = std::format("{}/models/{}:streamGenerateContent?alt=sse", gemini_.base_url,
                         setting_string("model", gemini_.model));

  try {
    auto resolved = co_await resolve_files(*context);
    co_await HttpClient::stream(
        "POST", url, request_headers(), json::serialize(build_request(resolved)),
        [&](std::string_view data) -> Awaitable<void> {
          for (auto& ev : sse.feed(data)) {
            boost::system::error_code ec;
            auto v = json::parse(ev.data, ec);
            if (ec || !v.is_object()) continue;
            auto& chunk = v.as_object();
            if (auto* err = chunk.if_contains("error")) {
              api_error = json::serialize(*err);
              continue;
            }
            // Usage is cumulative: the last chunk's counts are the billable ones.
            if (auto* um = chunk.if_contains("usageMetadata"); um && um->is_object()) {
              auto num = [&](const char* k) -> int64_t {
                auto* n = um->as_object().if_contains(k);
                return n && n->is_number() ? n->to_number<int64_t>() : 0;
              };
              usage.reasoning_tokens = num("thoughtsTokenCount");
              usage.prompt_tokens = num("promptTokenCount") + num("toolUsePromptTokenCount");
              usage.completion_tokens = num("candidatesTokenCount") + *usage.reasoning_tokens;
              usage.cache_read_input_tokens = num("cachedContentTokenCount");
            }
            auto* cands = chunk.if_contains("candidates");
            if (!cands || !cands->is_array()) continue;
            co_await stop_ttfb_metrics();
            for (auto& cv : cands->as_array()) {
              auto& cand = cv.as_object();
              if (auto* content = cand.if_contains("content"); content && content->is_object())
                if (auto* parts = content->as_object().if_contains("parts"); parts && parts->is_array()) {
                  for (auto& pv : parts->as_array()) {
                    auto& part = pv.as_object();
                    if (auto* fc = part.if_contains("functionCall"); fc && fc->is_object()) {
                      // A turn that only calls tools produces no answer text, so the call ends TTFAT.
                      if (reports_ttfat()) co_await stop_ttfat_metrics();
                      auto id = str_at(fc->as_object(), "id");
                      if (id.empty()) id = new_call_id();
                      auto* args = fc->as_object().if_contains("args");
                      adapter().store_thought_signature(id, str_at(part, "thoughtSignature"));
                      calls.push_back({str_at(fc->as_object(), "name"), id,
                                       args && args->is_object() ? args->as_object() : json::object{}, context});
                    } else if (auto text = str_at(part, "text"); !text.empty()) {
                      auto* thought = part.if_contains("thought");
                      if (thought && thought->is_bool() && thought->as_bool()) {
                        // Thoughts arrive whole, so each is bracketed on its own.
                        co_await push_frame(std::make_shared<LLMThoughtStartFrame>());
                        co_await push_frame(std::make_shared<LLMThoughtTextFrame>(text));
                        co_await push_frame(std::make_shared<LLMThoughtEndFrame>());
                      } else {
                        co_await push_llm_text(text);
                      }
                    }
                  }
                }
              if (auto r = str_at(cand, "finishReason"); !r.empty()) finish_reason = r;
            }
          }
        },
        Seconds(30), Seconds(gemini_.stream_idle_timeout_secs));
  } catch (...) {
    error = std::current_exception();
  }
  if (error && is_cancellation(error)) std::rethrow_exception(error);
  usage.total_tokens = usage.prompt_tokens + usage.completion_tokens;
  if (usage.total_tokens > 0) co_await start_llm_usage_metrics(usage);

  if (error) {
    co_await push_error("LLM completion error: " + exception_message(error), error);
  } else if (api_error) {
    co_await push_error("Gemini error: " + *api_error);
  } else {
    if (!finish_reason.empty() && finish_reason != "STOP" && finish_reason != "FINISH_REASON_UNSPECIFIED")
      logger::warning("{}: response incomplete, the model stopped for {}", name(), finish_reason);
    co_await run_function_calls(std::move(calls));
  }

  co_await stop_processing_metrics();
  co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
}

Awaitable<std::optional<std::string>> GeminiLLMService::run_inference(const LLMContext& context,
                                                                      InferenceOptions options) {
  auto url = std::format("{}/models/{}:generateContent", gemini_.base_url, setting_string("model", gemini_.model));
  auto resolved = co_await resolve_files(context);
  auto res = co_await HttpClient::request("POST", url, request_headers(), json::serialize(build_request(resolved, options)),
                                          Seconds(options.timeout_secs.value_or(DEFAULT_INFERENCE_TIMEOUT_SECS)));
  auto v = json::parse(res.body).as_object();
  auto* cands = v.if_contains("candidates");
  if (!cands || !cands->is_array() || cands->as_array().empty()) co_return std::nullopt;
  std::string text;
  auto& cand = cands->as_array()[0].as_object();
  if (auto* content = cand.if_contains("content"); content && content->is_object())
    if (auto* parts = content->as_object().if_contains("parts"); parts && parts->is_array())
      for (auto& p : parts->as_array()) {
        auto* thought = p.as_object().if_contains("thought");
        if (!(thought && thought->is_bool() && thought->as_bool())) text += str_at(p.as_object(), "text");
      }
  co_return text;
}

Awaitable<StructuredInferenceResult> GeminiLLMService::run_structured_inference(const LLMContext& context,
                                                                                InferenceOptions options) {
  if (!options.response_schema) throw std::invalid_argument(name() + ": run_structured_inference needs a response_schema");
  constexpr double DEFAULT_TIMEOUT_SECS = 30.0;
  double timeout = options.timeout_secs.value_or(DEFAULT_TIMEOUT_SECS);
  auto url = std::format("{}/models/{}:generateContent", gemini_.base_url, setting_string("model", gemini_.model));
  auto resolved = co_await resolve_files(context);
  auto body = json::serialize(build_request(resolved, options));
  HttpResponse res;
  bool timed_out = false;
  try {
    res = co_await wait_for(HttpClient::request("POST", url, request_headers(), body, Seconds(timeout)),
                            Seconds(timeout));
  } catch (const TimeoutError&) {
    timed_out = true;
  }
  if (timed_out) throw std::runtime_error(name() + ": request timed out after " + std::to_string(timeout) + " s");

  boost::system::error_code ec;
  auto parsed_body = json::parse(res.body, ec);
  if (ec || !parsed_body.is_object()) throw std::runtime_error(name() + ": the response is not a JSON object");
  auto& root = parsed_body.as_object();
  StructuredInferenceResult out;
  out.headers = std::move(res.headers);

  if (auto* um = root.if_contains("usageMetadata"); um && um->is_object()) {
    auto num = [&](const char* k) -> int64_t {
      auto* n = um->as_object().if_contains(k);
      return n && n->is_number() ? n->to_number<int64_t>() : 0;
    };
    int64_t thoughts = num("thoughtsTokenCount");
    out.usage.prompt_tokens = num("promptTokenCount") + num("toolUsePromptTokenCount");
    out.usage.completion_tokens = num("candidatesTokenCount") + thoughts;
    out.usage.total_tokens = out.usage.prompt_tokens + out.usage.completion_tokens;
    out.usage.reasoning_tokens = thoughts;
  }

  std::string finish_reason;
  if (auto* cands = root.if_contains("candidates"); cands && cands->is_array() && !cands->as_array().empty()) {
    if (!cands->as_array()[0].is_object()) throw std::runtime_error(name() + ": unexpected response shape");
    auto& cand = cands->as_array()[0].as_object();
    finish_reason = str_at(cand, "finishReason");
    if (auto* content = cand.if_contains("content"); content && content->is_object())
      if (auto* parts = content->as_object().if_contains("parts"); parts && parts->is_array())
        for (auto& p : parts->as_array()) {
          if (!p.is_object()) continue;
          auto* thought = p.as_object().if_contains("thought");
          if (!(thought && thought->is_bool() && thought->as_bool())) out.text += str_at(p.as_object(), "text");
        }
  }
  if (out.text.empty()) {
    std::string block;
    if (auto* feedback = root.if_contains("promptFeedback"); feedback && feedback->is_object())
      block = str_at(feedback->as_object(), "blockReason");
    throw std::runtime_error(std::format("{}: the response has no text (blockReason={}, finishReason={})", name(), block,
                                         finish_reason));
  }
  out.parsed = json::parse(out.text, ec);
  if (ec) throw std::runtime_error(name() + ": the response text is not valid JSON: " + ec.message());
  co_return out;
}

}  // namespace pipecat
