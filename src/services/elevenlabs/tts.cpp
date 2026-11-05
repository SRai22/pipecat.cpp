#include "pipecat/services/elevenlabs/tts.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <initializer_list>
#include <stdexcept>
#include <utility>

#include "pipecat/adapters/tts/services/elevenlabs_adapter.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {
constexpr double KEEPALIVE_SECS = 10.0;

constexpr const char* VOICE_SETTING_KEYS[] = {"stability", "similarity_boost", "style", "use_speaker_boost", "speed"};

json::object initial_settings(const ElevenLabsTTSOptions& o) {
  json::object s{{"model", o.model}, {"voice", o.voice_id}};
  if (!o.language.empty()) s["language"] = o.language;
  if (o.apply_text_normalization) s["apply_text_normalization"] = *o.apply_text_normalization;
  for (auto key : VOICE_SETTING_KEYS)
    if (auto* v = o.voice_settings.if_contains(key); v && !v->is_null()) s[key] = *v;
  return s;
}

TTSServiceOptions tts_options(const ElevenLabsTTSOptions& o) {
  auto tts = o.tts;
  if (o.word_timestamps) tts.push_text_frames = false;  // words replace the per-sentence text frames
  return tts;
}

bool changed_any(const json::object& changed, std::initializer_list<const char*> keys) {
  for (auto k : keys)
    if (changed.contains(k)) return true;
  return false;
}
}  // namespace

bool elevenlabs_model_supports_language(const std::string& model) {
  return model == "eleven_flash_v2_5" || model == "eleven_turbo_v2_5";
}

std::string output_format_from_sample_rate(int sample_rate) {
  switch (sample_rate) {
    case 8000: case 16000: case 22050: case 24000: case 32000: case 44100: case 48000:
      return "pcm_" + std::to_string(sample_rate);
  }
  throw std::invalid_argument(std::format("ElevenLabs TTS does not support a sample rate of {} Hz", sample_rate));
}

ElevenLabsTTSService::ElevenLabsTTSService(ElevenLabsTTSOptions options)
    : TTSService(initial_settings(options), tts_options(options), "ElevenLabsTTSService"),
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
        pending_final_.clear();
        finish_on_final_.clear();
        partial_word_.clear();
        co_await call_event_handler("on_connected");
      });
}

ElevenLabsTTSService::~ElevenLabsTTSService() = default;

bool ElevenLabsTTSService::is_connected() const { return ws_->is_connected(); }

std::string ElevenLabsTTSService::build_url() const {
  auto model = setting_string("model", eleven_.model);
  auto url = std::format("{}/v1/text-to-speech/{}/multi-stream-input?model_id={}&output_format={}&auto_mode={}",
                         eleven_.url, url_encode(setting_string("voice", eleven_.voice_id)), url_encode(model),
                         output_format_from_sample_rate(sample_rate()), eleven_.auto_mode ? "true" : "false");
  if (eleven_.enable_ssml_parsing) url += std::format("&enable_ssml_parsing={}", *eleven_.enable_ssml_parsing);
  if (eleven_.enable_logging) url += std::format("&enable_logging={}", *eleven_.enable_logging);
  if (auto normalization = setting_string("apply_text_normalization"); !normalization.empty())
    url += "&apply_text_normalization=" + url_encode(normalization);
  if (auto language = setting_string("language"); !language.empty()) {
    if (elevenlabs_model_supports_language(model)) {
      url += "&language_code=" + url_encode(language);
    } else {
      logger::warning("{}: language {} not applied: model {} does not take a language code", name(), language, model);
    }
  }
  return url;
}

Awaitable<void> ElevenLabsTTSService::start(std::shared_ptr<StartFrame> frame) {
  co_await TTSService::start(frame);
  output_format_from_sample_rate(sample_rate());  // fail now, not at the first connection
  if (eleven_.connect_on_start) co_await ws_->connect();
  // The keepalive only talks to a connected socket, so it can run for a service that connects later.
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
    if (auto voice_settings = current_voice_settings(); !voice_settings.empty()) init["voice_settings"] = voice_settings;
    co_await ws_->send_text(json::serialize(init));
    context_init_sent_.insert(context_id);
  }
  co_await ws_->send_text(json::serialize(json::object{{"text", text + " "}, {"context_id", context_id}}));
}

Awaitable<void> ElevenLabsTTSService::flush_audio(const std::string& context_id) {
  if (!ws_->is_connected() || !context_init_sent_.contains(context_id)) {
    // A context closed by a voice-setting change ends with the isFinal still on its way.
    if (ws_->is_connected() && pending_final_.contains(context_id)) {
      finish_on_final_.insert(context_id);
      co_return;
    }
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
  pending_final_.erase(context_id);
  finish_on_final_.erase(context_id);
  partial_word_.erase(context_id);
}

json::object ElevenLabsTTSService::current_voice_settings() const {
  json::object out;
  for (auto key : VOICE_SETTING_KEYS)
    if (auto* v = settings().if_contains(key); v && !v->is_null()) out[key] = *v;
  return out;
}

Awaitable<void> ElevenLabsTTSService::close_open_contexts() {
  // Contexts with an init message sent are the open ones. The next text for each re-initializes it
  // with the voice settings in force by then.
  auto open = std::exchange(context_init_sent_, {});
  if (!ws_->is_connected()) co_return;
  for (auto& id : open) {
    ++pending_final_[id];
    co_await ws_->send_text(json::serialize(json::object{{"context_id", id}, {"close_context", true}}));
  }
}

Awaitable<json::object> ElevenLabsTTSService::update_settings(json::object delta) {
  auto changed = co_await TTSService::update_settings(std::move(delta));
  // A null written over a setting that was never set is not a change.
  for (auto it = changed.begin(); it != changed.end();) {
    auto* now = settings().if_contains(it->key());
    if (it->value().is_null() && (!now || now->is_null())) {
      it = changed.erase(it);
    } else {
      ++it;
    }
  }
  if (changed.empty()) co_return changed;
  if (changed_any(changed, {"voice", "model", "language", "apply_text_normalization"})) {
    // Part of the connection URL. A service that is not connected picks the change up when it connects.
    if (ws_->is_connected()) {
      co_await ws_->disconnect();
      co_await ws_->connect();
    }
  } else if (changed_any(changed, {"stability", "similarity_boost", "style", "use_speaker_boost", "speed"})) {
    co_await close_open_contexts();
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
    if (auto pending = pending_final_.find(context_id); pending != pending_final_.end()) {
      if (--pending->second <= 0) pending_final_.erase(pending);
      // Confirms a close we sent; the response is still going unless its turn already ended.
      if (pending_final_.contains(context_id) || !finish_on_final_.contains(context_id)) co_return;
    }
    finish_on_final_.erase(context_id);
    context_init_sent_.erase(context_id);
    if (auto partial = partial_word_.find(context_id); partial != partial_word_.end()) {
      auto word = std::move(partial->second);
      partial_word_.erase(partial);
      co_await push_word(context_id, std::move(word));
    }
    co_await remove_audio_context(context_id);
    co_return;
  }
  std::string pcm;
  if (auto* audio = msg.if_contains("audio"); audio && audio->is_string() && !audio->as_string().empty())
    pcm = base64_decode(audio->as_string());
  const json::object* alignment = nullptr;
  if (auto* a = msg.if_contains("alignment"); eleven_.word_timestamps && a && a->is_object()) alignment = &a->as_object();
  if (alignment) {
    co_await append_aligned_audio(context_id, std::move(pcm), alignment);
  } else if (!pcm.empty()) {
    co_await append_audio(context_id, std::move(pcm));
  }
  if (auto* err = msg.if_contains("error"); err && !err->is_null())
    co_await push_error("ElevenLabs error: " + json::serialize(*err));
}

Awaitable<void> ElevenLabsTTSService::push_word(const std::string& context_id, std::string word) {
  if (word.empty()) co_return;
  auto t = std::make_shared<TTSTextFrame>(std::move(word), "word");
  t->context_id = context_id;
  t->will_be_spoken = true;
  co_await append_to_audio_context(context_id, t);
}

Awaitable<void> ElevenLabsTTSService::append_aligned_audio(const std::string& context_id, std::string pcm,
                                                           const json::object* alignment) {
  // `alignment` times each character from the start of this chunk's audio. A word's frame goes into the
  // audio where the word starts, so the output transport sends it as that word plays. A word that began in
  // an earlier chunk is placed at the start of the chunk where it ends.
  const json::array* chars = nullptr;
  const json::array* starts = nullptr;
  if (auto* c = alignment->if_contains("chars"); c && c->is_array()) chars = &c->as_array();
  if (auto* s = alignment->if_contains("charStartTimesMs"); s && s->is_array()) starts = &s->as_array();
  auto& partial = partial_word_[context_id];
  const double bytes_per_ms = sample_rate() * 2 / 1000.0;
  size_t word_start_byte = 0;
  size_t written = 0;
  for (size_t i = 0; chars && i < chars->size(); ++i) {
    if (!(*chars)[i].is_string()) continue;
    std::string ch((*chars)[i].as_string());
    const bool space = ch.empty() || std::all_of(ch.begin(), ch.end(), [](unsigned char c) { return std::isspace(c); });
    if (space) {
      if (partial.empty()) continue;
      auto end = std::min(std::max(word_start_byte, written), pcm.size());
      if (end > written) co_await append_audio(context_id, pcm.substr(written, end - written));
      written = std::max(written, end);
      co_await push_word(context_id, std::exchange(partial, {}));
      continue;
    }
    if (partial.empty()) {
      double ms = 0;
      if (starts && i < starts->size() && (*starts)[i].is_number()) ms = (*starts)[i].to_number<double>();
      word_start_byte = std::min(static_cast<size_t>(std::max(ms, 0.0) * bytes_per_ms) & ~size_t{1}, pcm.size());
    }
    partial += ch;
  }
  if (written < pcm.size()) co_await append_audio(context_id, pcm.substr(written));
}

}  // namespace pipecat
