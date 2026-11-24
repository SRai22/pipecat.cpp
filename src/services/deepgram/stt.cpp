#include "pipecat/services/deepgram/stt.hpp"

#include <format>

#include "pipecat/clocks/clocks.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {
constexpr double KEEPALIVE_SECS = 5.0;
double now_secs() { return monotonic_ns() / 1e9; }
}  // namespace

DeepgramSTTService::DeepgramSTTService(DeepgramSTTOptions options)
    : STTService(json::object{{"model", options.model}, {"language", options.language}}, options.stt,
                 "DeepgramSTTService"),
      deepgram_(std::move(options)) {
  WebsocketConnectionOptions ws_options;
  // Deepgram closes connections that receive nothing for 10 seconds.
  ws_options.keepalive_interval = 1.0;
  ws_options.send_keepalive = [this]() -> Awaitable<void> {
    if (now_secs() - last_send_time_ < KEEPALIVE_SECS) co_return;
    last_send_time_ = now_secs();
    co_await ws_->send_text(R"({"type":"KeepAlive"})");
  };
  ws_ = std::make_unique<WebsocketConnection>(
      *this, [this]() { return WebsocketClient::connect(build_url(), {{"Authorization", "Token " + deepgram_.api_key}}); },
      [this](WebsocketMessage m) { return on_message(std::move(m)); },
      [this](std::exception_ptr e, bool permanent) -> Awaitable<void> {
        co_await push_error("Deepgram connection error: " + exception_message(e), e, false, std::nullopt, permanent);
        co_await call_event_handler("on_connection_error", exception_message(e));
      },
      [this]() -> Awaitable<void> { co_await call_event_handler("on_connected"); }, std::move(ws_options));
}

DeepgramSTTService::~DeepgramSTTService() = default;

std::string DeepgramSTTService::build_url() const {
  auto b = [](bool v) { return v ? "true" : "false"; };
  auto url = std::format("{}?model={}&language={}&encoding=linear16&sample_rate={}&channels=1&interim_results={}"
                         "&smart_format={}&punctuate={}&vad_events=false",
                         deepgram_.url, url_encode(setting_string("model", deepgram_.model)),
                         url_encode(setting_string("language", deepgram_.language)), sample_rate(),
                         b(deepgram_.interim_results), b(deepgram_.smart_format), b(deepgram_.punctuate));
  for (auto& [k, v] : deepgram_.extra_params) url += "&" + url_encode(k) + "=" + url_encode(v);
  return url;
}

Awaitable<void> DeepgramSTTService::start(std::shared_ptr<StartFrame> frame) {
  co_await STTService::start(frame);
  co_await ws_->connect();
  last_send_time_ = now_secs();
}

Awaitable<void> DeepgramSTTService::stop(std::shared_ptr<EndFrame> frame) {
  co_await STTService::stop(frame);
  if (ws_->is_connected()) {
    try {
      co_await ws_->send_text(R"({"type":"CloseStream"})");
    } catch (const ConnectionError& e) {
      logger::warning("{}: could not send CloseStream: {}", name(), e.what());
    }
  }
  co_await ws_->disconnect();
  co_await call_event_handler("on_disconnected");
}

Awaitable<void> DeepgramSTTService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await STTService::cancel(frame);
  co_await ws_->disconnect();
}

Awaitable<void> DeepgramSTTService::run_stt(const std::string& audio) {
  if (!ws_->is_connected() && is_usable()) ws_->connect_in_background();  // process_frame must not wait for it
  if (!ws_->is_connected()) co_return;  // not connected yet: this audio is dropped
  last_send_time_ = now_secs();
  co_await ws_->send_binary(audio);
}

Awaitable<void> DeepgramSTTService::on_user_stopped_speaking() {
  // https://developers.deepgram.com/docs/finalize
  if (!ws_->is_connected()) co_return;
  request_finalize();
  co_await ws_->send_text(R"({"type":"Finalize"})");
}

Awaitable<json::object> DeepgramSTTService::update_settings(json::object delta) {
  auto changed = co_await STTService::update_settings(std::move(delta));
  // Model and language are connection parameters: reconnect to apply them.
  if (changed.contains("model") || changed.contains("language")) {
    co_await ws_->disconnect();
    co_await ws_->connect();
  }
  co_return changed;
}

Awaitable<void> DeepgramSTTService::on_message(WebsocketMessage m) {
  boost::system::error_code ec;
  auto v = json::parse(m.data, ec);
  if (ec || !v.is_object()) co_return;
  auto& msg = v.as_object();
  auto* type = msg.if_contains("type");
  if (!type || !type->is_string() || type->as_string() != "Results") co_return;

  auto* channel = msg.if_contains("channel");
  if (!channel || !channel->is_object()) co_return;
  auto* alts = channel->as_object().if_contains("alternatives");
  if (!alts || !alts->is_array() || alts->as_array().empty()) co_return;
  auto& alt = alts->as_array()[0].as_object();
  std::string transcript = alt.contains("transcript") ? std::string(alt.at("transcript").as_string()) : "";

  std::optional<std::string> language;
  if (auto* langs = alt.if_contains("languages"); langs && langs->is_array() && !langs->as_array().empty())
    language = std::string(langs->as_array()[0].as_string());

  auto flag = [&](const char* key) {
    auto* f = msg.if_contains(key);
    return f && f->is_bool() && f->as_bool();
  };
  if (flag("is_final")) {
    bool from_finalize = flag("from_finalize");
    if (from_finalize) confirm_finalize();
    if (!transcript.empty()) {
      co_await push_transcription(transcript, language, v);
    } else if (from_finalize) {
      // The transcript already came with an earlier is_final.
      co_await stop_ttfb_metrics();
      co_await push_transcription_finalized();
    }
  } else if (!transcript.empty()) {
    co_await push_interim_transcription(transcript, language, v);
  }
}

}  // namespace pipecat
