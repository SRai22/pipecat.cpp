#include "pipecat/services/cartesia/tts.hpp"

#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

CartesiaTTSService::CartesiaTTSService(CartesiaTTSOptions options)
    : TTSService(json::object{{"model", options.model}, {"voice", options.voice_id}, {"language", options.language}},
                 options.tts, "CartesiaTTSService"),
      cartesia_(std::move(options)) {
  WebsocketConnectionOptions ws_options;
  ws_options.on_reconnecting = [this]() { return close_connection_contexts(); };
  ws_ = std::make_unique<WebsocketConnection>(
      *this,
      [this]() {
        return WebsocketClient::connect(cartesia_.url, {{"X-API-Key", cartesia_.api_key},
                                                        {"Cartesia-Version", cartesia_.cartesia_version}});
      },
      [this](WebsocketMessage m) { return on_message(std::move(m)); },
      [this](std::exception_ptr e, bool permanent) -> Awaitable<void> {
        co_await push_error("Cartesia connection error: " + exception_message(e), e, false, std::nullopt, permanent);
        co_await call_event_handler("on_connection_error", exception_message(e));
      },
      [this]() -> Awaitable<void> { co_await call_event_handler("on_connected"); }, std::move(ws_options));
}

CartesiaTTSService::~CartesiaTTSService() = default;

json::object CartesiaTTSService::build_msg(const std::string& text, bool continue_transcript,
                                           const std::string& context_id) const {
  json::object msg{{"transcript", text},
                   {"continue", continue_transcript},
                   {"context_id", context_id},
                   {"model_id", setting_string("model", cartesia_.model)},
                   {"voice", json::object{{"mode", "id"}, {"id", setting_string("voice", cartesia_.voice_id)}}},
                   {"output_format", json::object{{"container", "raw"},
                                                  {"encoding", cartesia_.encoding},
                                                  {"sample_rate", sample_rate()}}},
                   {"add_timestamps", false}};
  auto language = setting_string("language", cartesia_.language);
  if (!language.empty()) msg["language"] = language;
  return msg;
}

Awaitable<void> CartesiaTTSService::start(std::shared_ptr<StartFrame> frame) {
  co_await TTSService::start(frame);
  co_await ws_->connect();
}

Awaitable<void> CartesiaTTSService::stop(std::shared_ptr<EndFrame> frame) {
  co_await TTSService::stop(frame);
  co_await close_connection_contexts();
  co_await ws_->disconnect();
  co_await call_event_handler("on_disconnected");
}

Awaitable<void> CartesiaTTSService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await TTSService::cancel(frame);
  co_await close_connection_contexts();
  co_await ws_->disconnect();
}

Awaitable<void> CartesiaTTSService::run_tts(const std::string& text, const std::string& context_id) {
  if (!ws_->is_connected() && is_usable()) co_await ws_->connect();
  // A trailing space lets Cartesia join sentences of one context naturally.
  co_await ws_->send_text(json::serialize(build_msg(text + " ", true, context_id)));
}

Awaitable<void> CartesiaTTSService::flush_audio(const std::string& context_id) {
  if (!ws_->is_connected()) {
    co_await remove_audio_context(context_id);
    co_return;
  }
  co_await ws_->send_text(json::serialize(build_msg("", false, context_id)));
}

Awaitable<void> CartesiaTTSService::on_audio_context_interrupted(const std::string& context_id) {
  if (ws_->is_connected())
    co_await ws_->send_text(json::serialize(json::object{{"context_id", context_id}, {"cancel", true}}));
}

Awaitable<json::object> CartesiaTTSService::update_settings(json::object delta) {
  co_return co_await TTSService::update_settings(std::move(delta));
}

Awaitable<void> CartesiaTTSService::on_message(WebsocketMessage m) {
  boost::system::error_code ec;
  auto v = json::parse(m.data, ec);
  if (ec || !v.is_object()) co_return;
  auto& msg = v.as_object();
  auto* type = msg.if_contains("type");
  auto* ctx = msg.if_contains("context_id");
  if (!type || !type->is_string()) co_return;
  std::string context_id = ctx && ctx->is_string() ? std::string(ctx->as_string()) : "";
  if (!context_id.empty() && !audio_context_available(context_id)) co_return;  // interrupted

  auto t = type->as_string();
  if (t == "chunk") {
    co_await append_audio(context_id, base64_decode(msg.at("data").as_string()));
  } else if (t == "done") {
    co_await remove_audio_context(context_id);
  } else if (t == "error") {
    co_await push_error("Cartesia error: " + json::serialize(msg));
    if (!context_id.empty()) co_await remove_audio_context(context_id);
  }
}

}  // namespace pipecat
