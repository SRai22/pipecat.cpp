#include "pipecat/services/elevenlabs/tts.hpp"

#include <format>

#include "pipecat/adapters/tts/services/elevenlabs_adapter.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat {

namespace json = boost::json;

namespace {
constexpr double KEEPALIVE_SECS = 10.0;
}

ElevenLabsTTSService::ElevenLabsTTSService(ElevenLabsTTSOptions options)
    : TTSService(json::object{{"model", options.model}, {"voice", options.voice_id}}, options.tts,
                 "ElevenLabsTTSService"),
      eleven_(std::move(options)) {
  ws_ = std::make_unique<WebsocketConnection>(
      *this, [this]() { return WebsocketClient::connect(build_url(), {{"xi-api-key", eleven_.api_key}}); },
      [this](WebsocketMessage m) { return on_message(std::move(m)); },
      [this](std::exception_ptr e) -> Awaitable<void> {
        co_await push_error("ElevenLabs connection error: " + exception_message(e), e);
        co_await call_event_handler("on_connection_error", exception_message(e));
      },
      [this]() -> Awaitable<void> {
        context_init_sent_.clear();
        co_await call_event_handler("on_connected");
      });
}

ElevenLabsTTSService::~ElevenLabsTTSService() = default;

std::string ElevenLabsTTSService::build_url() const {
  return std::format("{}/v1/text-to-speech/{}/multi-stream-input?model_id={}&output_format=pcm_{}&auto_mode={}",
                     eleven_.url, url_encode(setting_string("voice", eleven_.voice_id)),
                     url_encode(setting_string("model", eleven_.model)), sample_rate(),
                     eleven_.auto_mode ? "true" : "false");
}

Awaitable<void> ElevenLabsTTSService::start(std::shared_ptr<StartFrame> frame) {
  co_await TTSService::start(frame);
  co_await ws_->connect();
  if (!keepalive_task_) keepalive_task_ = create_task(keepalive_handler(), "keepalive");
}

Awaitable<void> ElevenLabsTTSService::stop(std::shared_ptr<EndFrame> frame) {
  co_await TTSService::stop(frame);
  if (keepalive_task_) co_await cancel_task(std::exchange(keepalive_task_, nullptr));
  co_await ws_->disconnect();
  co_await call_event_handler("on_disconnected");
}

Awaitable<void> ElevenLabsTTSService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await TTSService::cancel(frame);
  if (keepalive_task_) co_await cancel_task(std::exchange(keepalive_task_, nullptr));
  co_await ws_->disconnect();
}

std::shared_ptr<BaseExpressionAdapter> ElevenLabsTTSService::get_expression_adapter() {
  static const auto audio_tags = std::make_shared<ElevenLabsAudioTagExpressionAdapter>();
  auto model = setting_string("model", eleven_.model);
  if (model.starts_with("eleven_v3") || model.starts_with("eleven_v4")) return audio_tags;
  return TTSService::get_expression_adapter();
}

Awaitable<void> ElevenLabsTTSService::run_tts(const std::string& text, const std::string& context_id) {
  if (!context_init_sent_.contains(context_id)) {
    // A context starts with a single space, carrying its voice settings.
    json::object init{{"text", " "}, {"context_id", context_id}};
    if (!eleven_.voice_settings.empty()) init["voice_settings"] = eleven_.voice_settings;
    co_await ws_->send_text(json::serialize(init));
    context_init_sent_.insert(context_id);
  }
  co_await ws_->send_text(json::serialize(json::object{{"text", text + " "}, {"context_id", context_id}}));
}

Awaitable<void> ElevenLabsTTSService::flush_audio(const std::string& context_id) {
  if (!ws_->is_connected() || !context_init_sent_.contains(context_id)) {
    co_await remove_audio_context(context_id);
    co_return;
  }
  // Closing the context makes ElevenLabs send the rest of the audio, then isFinal.
  co_await ws_->send_text(json::serialize(json::object{{"context_id", context_id}, {"close_context", true}}));
}

Awaitable<void> ElevenLabsTTSService::on_audio_context_interrupted(const std::string& context_id) {
  if (ws_->is_connected() && context_init_sent_.contains(context_id))
    co_await ws_->send_text(json::serialize(json::object{{"context_id", context_id}, {"close_context", true}}));
  context_init_sent_.erase(context_id);
}

Awaitable<json::object> ElevenLabsTTSService::update_settings(json::object delta) {
  auto changed = co_await TTSService::update_settings(std::move(delta));
  // Voice and model are part of the connection URL.
  if (changed.contains("voice") || changed.contains("model")) {
    co_await ws_->disconnect();
    co_await ws_->connect();
  }
  co_return changed;
}

Awaitable<void> ElevenLabsTTSService::keepalive_handler() {
  while (true) {
    co_await sleep(Seconds(KEEPALIVE_SECS));
    if (ws_->is_connected()) co_await ws_->send_text(R"({"text":""})");
  }
}

Awaitable<void> ElevenLabsTTSService::on_message(WebsocketMessage m) {
  boost::system::error_code ec;
  auto v = json::parse(m.data, ec);
  if (ec || !v.is_object()) co_return;
  auto& msg = v.as_object();
  std::string context_id;
  if (auto* c = msg.if_contains("contextId"); c && c->is_string()) context_id = std::string(c->as_string());
  if (context_id.empty() || !audio_context_available(context_id)) co_return;  // interrupted
  if (auto* final = msg.if_contains("isFinal"); final && final->is_bool() && final->as_bool()) {
    context_init_sent_.erase(context_id);
    co_await remove_audio_context(context_id);
    co_return;
  }
  if (auto* audio = msg.if_contains("audio"); audio && audio->is_string() && !audio->as_string().empty())
    co_await append_audio(context_id, base64_decode(audio->as_string()));
  if (auto* err = msg.if_contains("error"); err && !err->is_null())
    co_await push_error("ElevenLabs error: " + json::serialize(*err));
}

}  // namespace pipecat
