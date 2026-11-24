// ElevenLabs streaming TTS over WebSocket (multi-stream input).
#pragma once

#include <map>
#include <memory>
#include <set>
#include <string>

#include "pipecat/services/tts_service.hpp"
#include "pipecat/services/websocket_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Models that accept a `language_code` in the connection URL.
bool elevenlabs_model_supports_language(const std::string& model);

/// The `output_format` for a sample rate (`pcm_16000`...). Throws std::invalid_argument for a rate
/// ElevenLabs does not offer: 8000, 16000, 22050, 24000, 32000, 44100 and 48000 are supported.
std::string output_format_from_sample_rate(int sample_rate);

struct ElevenLabsTTSOptions {
  std::string api_key;
  std::string voice_id;
  std::string model = "eleven_flash_v2_5";
  std::string url = "wss://api.elevenlabs.io";
  /// Initial voice settings: any of "stability", "similarity_boost", "style" (numbers),
  /// "use_speaker_boost" (bool) and "speed" (number). Changeable at runtime like any setting.
  boost::json::object voice_settings;
  /// ISO code sent as `language_code`. Only multilingual models accept it (see
  /// `elevenlabs_model_supports_language`); for any other model it is left out with a warning.
  std::string language;
  /// "auto", "on" or "off", sent as `apply_text_normalization`; unset leaves it to ElevenLabs.
  std::optional<std::string> apply_text_normalization;
  std::optional<bool> enable_ssml_parsing;
  std::optional<bool> enable_logging;
  bool auto_mode = true;
  /// Open the WebSocket when the pipeline starts (the default). When false the connection is made by
  /// the first text to speak, so an idle service holds no connection to ElevenLabs.
  bool connect_on_start = true;
  /// Push one TTSTextFrame per word, placed in the audio where the word starts (from the `alignment`
  /// ElevenLabs sends with each audio chunk), instead of one per sentence. As Python's ElevenLabs
  /// service, which is a word-timestamp TTS service.
  bool word_timestamps = true;
  TTSServiceOptions tts;
};

/// One ElevenLabs context per response; audio streams back into the matching
/// audio context, and `isFinal` completes it.
///
/// Settings (JSON, changeable at runtime with `TTSUpdateSettingsFrame`): `voice` (voice id), `model`,
/// `language`, `apply_text_normalization`, and the voice settings `stability`, `similarity_boost`,
/// `style`, `use_speaker_boost`, `speed`. A change to `voice`, `model`, `language` or
/// `apply_text_normalization` (all part of the connection URL) reconnects a connected service; an
/// unconnected one picks them up when it connects. A change to a voice setting closes the open
/// contexts, so the next text opens one with the new settings; the connection stays.
class ElevenLabsTTSService : public TTSService {
 public:
  explicit ElevenLabsTTSService(ElevenLabsTTSOptions options);
  ~ElevenLabsTTSService() override;

  /// The WebSocket URL for the current settings and sample rate.
  std::string build_url() const;
  bool is_connected() const;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> stop(std::shared_ptr<EndFrame> frame) override;
  Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) override;
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override;
  /// Audio tags on Eleven v3 and v4, otherwise none.
  std::shared_ptr<BaseExpressionAdapter> get_expression_adapter() override;
  Awaitable<void> flush_audio(const std::string& context_id) override;
  Awaitable<void> on_audio_context_interrupted(const std::string& context_id) override;

 protected:
  Awaitable<boost::json::object> update_settings(boost::json::object delta) override;

 private:
  boost::json::object current_voice_settings() const;
  Awaitable<void> close_open_contexts();
  Awaitable<void> on_message(WebsocketMessage msg);
  Awaitable<void> append_aligned_audio(const std::string& context_id, std::string pcm,
                                       const boost::json::object* alignment);

  ElevenLabsTTSOptions eleven_;
  std::unique_ptr<WebsocketConnection> ws_;
  std::set<std::string> context_init_sent_;
  /// Contexts closed by a voice-setting change whose `isFinal` has not arrived yet. That `isFinal` only
  /// confirms the close: the response goes on in the same audio context, whose next text opens it
  /// again with the new settings, so it must not end the context.
  std::map<std::string, int> pending_final_;
  /// Closed contexts whose turn has ended: the `isFinal` still on its way is the one that ends them.
  std::set<std::string> finish_on_final_;
  /// Per context, the word whose characters have started arriving but not ended yet.
/// A word whose end has not arrived yet, with where it starts in the context's audio (seconds).
  struct PartialWord {
    std::string text;
    double start = 0;
  };
  std::map<std::string, PartialWord> partial_word_;
};

}  // namespace pipecat
