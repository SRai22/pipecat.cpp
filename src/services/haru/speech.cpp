#include "pipecat/services/haru/speech.hpp"

#include "pipecat/clocks/clocks.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {
/// Seconds without new text after which what was said so far counts as a sentence.
constexpr double TEXT_PAUSE_SECS = 1.2;
double now_secs() { return monotonic_ns() / 1e9; }

bool ends_sentence(const std::string& text) {
  size_t end = text.find_last_not_of(" \t\n\"')]");
  return end != std::string::npos && (text[end] == '.' || text[end] == '!' || text[end] == '?');
}
}  // namespace

HaruSpeechService::HaruSpeechService(HaruSpeechOptions options)
    : AIService(json::object{}, {.name = options.name}, "HaruSpeechService"), haru_(std::move(options)) {
  register_event_handler("on_connected");
  register_event_handler("on_ready");
  register_event_handler("on_connection_error");
  WebsocketConnectionOptions ws_options;
  // A new connection is a new conversation on the sidecar, so there is nothing to resume.
  ws_ = std::make_unique<WebsocketConnection>(
      *this, [this]() { return WebsocketClient::connect(haru_.url); },
      [this](WebsocketMessage m) { return on_message(std::move(m)); },
      [this](std::exception_ptr e, bool permanent) -> Awaitable<void> {
        ready_ = false;
        co_await push_error("Haru connection error: " + exception_message(e), e, false, std::nullopt, permanent);
        co_await call_event_handler("on_connection_error", exception_message(e));
      },
      [this]() -> Awaitable<void> {
        ready_ = false;
        send_resampler_.reset();
        co_await ws_->send_text(json::serialize(haru_.session));
        co_await call_event_handler("on_connected");
      },
      std::move(ws_options));
}

HaruSpeechService::~HaruSpeechService() = default;

Awaitable<void> HaruSpeechService::start(std::shared_ptr<StartFrame> frame) {
  co_await AIService::start(frame);
  co_await ws_->connect();
}

Awaitable<void> HaruSpeechService::stop(std::shared_ptr<EndFrame> frame) {
  co_await AIService::stop(frame);
  ready_ = false;
  co_await flush_text();
  co_await ws_->disconnect();
}

Awaitable<void> HaruSpeechService::cancel(std::shared_ptr<CancelFrame> frame) {
  co_await AIService::cancel(frame);
  ready_ = false;
  pending_text_.clear();
  co_await ws_->disconnect();
}

Awaitable<void> HaruSpeechService::process_frame(FramePtr frame, FrameDirection direction) {
  co_await AIService::process_frame(frame, direction);

  auto* audio = frame_cast<AudioRawFrame>(frame);
  if (!audio || !is<InputAudioRawFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_return;
  }
  // The user's audio ends here: nothing downstream uses it.
  if (!ws_->is_connected() && is_usable()) ws_->connect_in_background();  // process_frame must not wait for it
  if (!ready_ || !ws_->is_connected()) co_return;  // this audio is dropped: the model is not listening yet

  std::exception_ptr error;
  try {
    co_await ws_->send_binary(audio->sample_rate == HARU_SAMPLE_RATE
                                  ? audio->audio
                                  : send_resampler_.resample(audio->audio, audio->sample_rate, HARU_SAMPLE_RATE));
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await push_error("Haru send error: " + exception_message(error), error);
  }
}

Awaitable<void> HaruSpeechService::on_message(WebsocketMessage m) {
  if (m.binary) {
    if (!ready_) co_return;
    co_await push_frame(std::make_shared<TTSAudioRawFrame>(std::move(m.data), HARU_SAMPLE_RATE, 1));
    // Audio arrives every 133 ms, so it also tells when the text has paused.
    if (!pending_text_.empty() && now_secs() - last_text_time_ >= TEXT_PAUSE_SECS) co_await flush_text();
    co_return;
  }
  boost::system::error_code ec;
  auto v = json::parse(m.data, ec);
  if (ec || !v.is_object()) co_return;
  auto& msg = v.as_object();
  auto* type = msg.if_contains("type");
  if (!type || !type->is_string()) co_return;

  if (type->as_string() == "ready") {
    ready_ = true;
    co_await call_event_handler("on_ready");
  } else if (type->as_string() == "text") {
    auto* text = msg.if_contains("text");
    if (text && text->is_string() && !text->as_string().empty()) {
      if (pending_text_.empty() && text->as_string().find_first_not_of(" \t\n") == std::string::npos) co_return;
      pending_text_ += std::string(text->as_string());
      last_text_time_ = now_secs();
      if (ends_sentence(pending_text_)) co_await flush_text();
    }
  } else if (type->as_string() == "error") {
    auto* message = msg.if_contains("message");
    co_await push_error("Haru server error: " + (message && message->is_string() ? std::string(message->as_string()) : m.data));
  }
}

Awaitable<void> HaruSpeechService::flush_text() {
  auto text = std::move(pending_text_);
  pending_text_.clear();
  size_t begin = text.find_first_not_of(" \t\n");
  if (begin == std::string::npos) co_return;
  text = text.substr(begin, text.find_last_not_of(" \t\n") + 1 - begin);
  co_await push_frame(std::make_shared<TTSTextFrame>(std::move(text), std::string(TextType::SENTENCE)));
}

}  // namespace pipecat
