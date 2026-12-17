#include "pipecat/services/elevenlabs/stt.hpp"

#include <format>

#include "pipecat/clocks/clocks.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

constexpr double KEEPALIVE_SECS = 5.0;
double now_secs() { return monotonic_ns() / 1e9; }

std::string audio_format(int sample_rate) {
  switch (sample_rate) {
    case 8000: case 16000: case 22050: case 24000: case 44100: case 48000:
      return "pcm_" + std::to_string(sample_rate);
  }
  logger::warning("ElevenLabsRealtimeSTTService: no audio format for {} Hz, using pcm_16000", sample_rate);
  return "pcm_16000";
}

std::string text_of(const json::object& o) {
  auto* t = o.if_contains("text");
  return t && t->is_string() ? trim(std::string(t->as_string())) : std::string();
}

std::optional<std::string> language_of(const json::object& o) {
  auto* l = o.if_contains("language_code");
  if (l && l->is_string()) return std::string(l->as_string());
  return std::nullopt;
}

bool is_error_type(std::string_view t) {
  for (auto e : {"error", "auth_error", "quota_exceeded", "transcriber_error", "input_error", "invalid_request",
                 "commit_throttled", "unaccepted_terms", "rate_limited", "queue_overflow", "resource_exhausted",
                 "session_time_limit_exceeded", "chunk_size_exceeded", "insufficient_audio_activity"})
    if (t == e) return true;
  return false;
}

}  // namespace

ElevenLabsRealtimeSTTService::ElevenLabsRealtimeSTTService(ElevenLabsRealtimeSTTOptions options)
    : STTService(json::object{{"model", options.model}, {"language", options.language}}, options.stt,
                 "ElevenLabsRealtimeSTTService"),
      elevenlabs_(std::move(options)) {
  WebsocketConnectionOptions ws_options;
  // Silence keeps the session open while the user is quiet.
  ws_options.keepalive_interval = 1.0;
  ws_options.send_keepalive = [this]() -> Awaitable<void> {
    if (now_secs() - last_send_time_ < KEEPALIVE_SECS) co_return;
    co_await send_audio(std::string(static_cast<size_t>(sample_rate() / 10) * 2, '\0'), false);
  };
  ws_ = std::make_unique<WebsocketConnection>(
      *this,
      [this]() { return WebsocketClient::connect(build_url(), {{"xi-api-key", elevenlabs_.api_key}}); },
      [this](WebsocketMessage m) { return on_message(std::move(m)); },
      [this](std::exception_ptr e, bool permanent) -> Awaitable<void> {
        co_await push_error("ElevenLabs connection error: " + exception_message(e), e, false, std::nullopt, permanent);
        co_await call_event_handler("on_connection_error", exception_message(e));
      },
      [this]() -> Awaitable<void> { co_await call_event_handler("on_connected"); }, std::move(ws_options));
}

ElevenLabsRealtimeSTTService::~ElevenLabsRealtimeSTTService() = default;

std::string ElevenLabsRealtimeSTTService::build_url() const {
  auto b = [](bool v) { return v ? "true" : "false"; };
  // A base URL with a scheme is used as given (a test points it at a local ws:// server).
  bool has_scheme = elevenlabs_.base_url.starts_with("ws://") || elevenlabs_.base_url.starts_with("wss://");
  auto url = std::format("{}{}/v1/speech-to-text/realtime?model_id={}&audio_format={}&commit_strategy={}",
                         has_scheme ? "" : "wss://", elevenlabs_.base_url, url_encode(setting_string("model", elevenlabs_.model)),
                         audio_format(sample_rate()), elevenlabs_.commit_strategy);
  if (auto lang = setting_string("language", elevenlabs_.language); !lang.empty())
    url += "&language_code=" + url_encode(lang);
  if (elevenlabs_.include_timestamps) url += std::string("&include_timestamps=") + b(true);
  if (elevenlabs_.include_language_detection) url += std::string("&include_language_detection=") + b(true);
  for (auto& [k, v] : elevenlabs_.extra_params) url += "&" + url_encode(k) + "=" + url_encode(v);
  return url;
}

Awaitable<void> ElevenLabsRealtimeSTTService::start(std::shared_ptr<StartFrame> frame) {
  co_await STTService::start(frame);
  co_await ws_->connect();
  last_send_time_ = now_secs();
}

Awaitable<void> ElevenLabsRealtimeSTTService::stop(std::shared_ptr<EndFrame> frame) {
  co_await STTService::stop(frame);
  co_await ws_->disconnect();
  co_await call_event_handler("on_disconnected");
}

Awaitable<void> ElevenLabsRealtimeSTTService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await STTService::cancel(frame);
  co_await ws_->disconnect();
}

Awaitable<void> ElevenLabsRealtimeSTTService::send_audio(const std::string& audio, bool commit) {
  last_send_time_ = now_secs();
  co_await ws_->send_text(json::serialize(json::object{{"message_type", "input_audio_chunk"},
                                                       {"audio_base_64", base64_encode(audio)},
                                                       {"commit", commit},
                                                       {"sample_rate", sample_rate()}}));
}

Awaitable<void> ElevenLabsRealtimeSTTService::run_stt(const std::string& audio) {
  if (!ws_->is_connected() && is_usable()) ws_->connect_in_background();  // process_frame must not wait for it
  // Until the connection is back, audio is dropped.
  if (ws_->is_connected()) co_await send_audio(audio, false);
}

Awaitable<void> ElevenLabsRealtimeSTTService::on_user_stopped_speaking() {
  if (elevenlabs_.commit_strategy != "manual" || !ws_->is_connected()) co_return;
  request_finalize();
  co_await send_audio("", true);
}

Awaitable<json::object> ElevenLabsRealtimeSTTService::update_settings(json::object delta) {
  auto changed = co_await STTService::update_settings(std::move(delta));
  if (!changed.empty() && ws_->is_connected()) {
    co_await ws_->disconnect();
    co_await ws_->connect();
  }
  co_return changed;
}

Awaitable<void> ElevenLabsRealtimeSTTService::on_message(WebsocketMessage m) {
  boost::system::error_code ec;
  auto v = json::parse(m.data, ec);
  if (ec || !v.is_object()) co_return;
  auto& msg = v.as_object();
  auto* t = msg.if_contains("message_type");
  if (!t || !t->is_string()) co_return;
  std::string type(t->as_string());

  if (type == "partial_transcript") {
    if (auto text = text_of(msg); !text.empty()) co_await push_interim_transcription(text, language_of(msg), v);
  } else if (type == "committed_transcript" || type == "committed_transcript_with_timestamps") {
    // With timestamps or language detection each commit arrives twice; only the
    // `_with_timestamps` message carries the language, so the plain one is skipped.
    bool paired = elevenlabs_.include_timestamps || elevenlabs_.include_language_detection;
    if (paired == (type == "committed_transcript")) co_return;
    if (elevenlabs_.commit_strategy == "manual") confirm_finalize();
    if (auto text = text_of(msg); !text.empty()) {
      co_await push_transcription(text, language_of(msg), v);
    } else {
      co_await stop_ttfb_metrics();
      co_await push_transcription_finalized();
    }
  } else if (is_error_type(type)) {
    auto* e = msg.if_contains("error");
    co_await push_error("ElevenLabs error: " + (e && e->is_string() ? std::string(e->as_string()) : type));
  }
}

//
// ElevenLabsSTTService (HTTP, one upload per speech segment)
//

namespace {

json::object initial_http_settings(const ElevenLabsSTTOptions& o) {
  json::object s{{"model", o.model}};
  if (!o.language.empty()) s["language"] = o.language;
  if (o.tag_audio_events) s["tag_audio_events"] = *o.tag_audio_events;
  if (!o.keyterms.empty()) {
    json::array terms;
    for (auto& t : o.keyterms) terms.push_back(json::value(t));
    s["keyterms"] = std::move(terms);
  }
  return s;
}

}  // namespace

ElevenLabsSTTService::ElevenLabsSTTService(ElevenLabsSTTOptions options)
    : SegmentedSTTService(initial_http_settings(options), options.stt, "ElevenLabsSTTService"),
      eleven_(std::move(options)) {}

std::string ElevenLabsSTTService::build_url() const {
  std::string url = eleven_.base_url + "/v1/speech-to-text";
  char sep = '?';
  for (auto& [k, v] : eleven_.extra_query_params) {
    url += sep;
    url += url_encode(k) + "=" + url_encode(v);
    sep = '&';
  }
  return url;
}

MultipartForm ElevenLabsSTTService::build_form(const std::string& wav) const {
  MultipartForm form;
  form.add_file("file", "audio.wav", "audio/x-wav", wav);
  form.add_field("model_id", setting_string("model", eleven_.model));
  if (auto language = setting_string("language"); !language.empty()) form.add_field("language_code", language);
  if (auto* tag = settings().if_contains("tag_audio_events"); tag && tag->is_bool())
    form.add_field("tag_audio_events", tag->as_bool() ? "true" : "false");
  if (auto* terms = settings().if_contains("keyterms"); terms && terms->is_array())
    for (auto& t : terms->as_array())
      if (t.is_string()) form.add_field("keyterms", std::string(t.as_string()));
  for (auto& [k, v] : eleven_.extra_form_fields) form.add_field(k, v);
  return form;
}

Awaitable<json::object> ElevenLabsSTTService::transcribe(std::string wav) {
  auto form = build_form(wav);
  Headers headers;
  headers.emplace_back("xi-api-key", eleven_.api_key);
  HttpResponse response;
  std::exception_ptr timed_out;
  try {
    response = co_await wait_for(HttpClient::post_multipart(build_url(), std::move(headers), std::move(form),
                                                             Seconds(eleven_.request_timeout_secs)),
                                 Seconds(eleven_.request_timeout_secs));
  } catch (const TimeoutError&) {
    timed_out = std::current_exception();
  }
  if (timed_out)
    throw std::runtime_error(std::format("ElevenLabs request timed out after {} s", eleven_.request_timeout_secs));
  boost::system::error_code ec;
  auto parsed = json::parse(response.body, ec);
  if (ec || !parsed.is_object()) throw std::runtime_error("ElevenLabs returned a response that is not a JSON object");
  co_return parsed.as_object();
}

Awaitable<void> ElevenLabsSTTService::run_segment(std::string audio) {
  co_await start_processing_metrics();
  auto result = co_await transcribe(std::move(audio));
  auto text = text_of(result);
  if (text.empty()) co_return;
  auto language = language_of(result).value_or("eng");
  co_await stop_processing_metrics();
  logger::debug("{}: transcription [{}]", name(), text);
  co_await push_transcription(text, language, json::value(result));
}

}  // namespace pipecat
