#include "pipecat/services/elevenlabs/stt.hpp"

#include <format>

#include "pipecat/clocks/clocks.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat {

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
  ws_ = std::make_unique<WebsocketConnection>(
      *this,
      [this]() { return WebsocketClient::connect(build_url(), {{"xi-api-key", elevenlabs_.api_key}}); },
      [this](WebsocketMessage m) { return on_message(std::move(m)); },
      [this](std::exception_ptr e) -> Awaitable<void> {
        co_await push_error("ElevenLabs connection error: " + exception_message(e), e);
        co_await call_event_handler("on_connection_error", exception_message(e));
      },
      [this]() -> Awaitable<void> { co_await call_event_handler("on_connected"); });
}

ElevenLabsRealtimeSTTService::~ElevenLabsRealtimeSTTService() = default;

std::string ElevenLabsRealtimeSTTService::build_url() const {
  auto b = [](bool v) { return v ? "true" : "false"; };
  auto url = std::format("wss://{}/v1/speech-to-text/realtime?model_id={}&audio_format={}&commit_strategy={}",
                         elevenlabs_.base_url, url_encode(setting_string("model", elevenlabs_.model)),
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
  if (!keepalive_task_) keepalive_task_ = create_task(keepalive_handler(), "keepalive");
}

Awaitable<void> ElevenLabsRealtimeSTTService::stop(std::shared_ptr<EndFrame> frame) {
  co_await STTService::stop(frame);
  if (keepalive_task_) co_await cancel_task(std::exchange(keepalive_task_, nullptr));
  co_await ws_->disconnect();
  co_await call_event_handler("on_disconnected");
}

Awaitable<void> ElevenLabsRealtimeSTTService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await STTService::cancel(frame);
  if (keepalive_task_) co_await cancel_task(std::exchange(keepalive_task_, nullptr));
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
  // The connection reconnects itself; audio arriving meanwhile is dropped.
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

Awaitable<void> ElevenLabsRealtimeSTTService::keepalive_handler() {
  // Silence keeps the session open while the user is quiet.
  while (true) {
    co_await sleep(Seconds(1.0));
    if (ws_->is_connected() && now_secs() - last_send_time_ >= KEEPALIVE_SECS)
      co_await send_audio(std::string(static_cast<size_t>(sample_rate() / 10) * 2, '\0'), false);
  }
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
    }
  } else if (is_error_type(type)) {
    auto* e = msg.if_contains("error");
    co_await push_error("ElevenLabs error: " + (e && e->is_string() ? std::string(e->as_string()) : type));
  }
}

}  // namespace pipecat
