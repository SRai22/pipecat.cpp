// Base class for text-to-speech services.
#pragma once

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>

#include "pipecat/adapters/tts/base_expression_adapter.hpp"
#include "pipecat/expressive/formatter.hpp"
#include "pipecat/services/ai_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Splits streamed text into sentences.
class SimpleTextAggregator {
 public:
  /// Adds text; returns the completed sentences.
  std::vector<std::string> aggregate(const std::string& text);
  /// Returns whatever is left and clears it.
  std::string flush();
  void reset() { text_.clear(); }
  const std::string& text() const { return text_; }

 private:
  std::string text_;
};

struct TTSServiceOptions {
  std::optional<std::string> name;
  /// Output rate; defaults to the pipeline's audio_out_sample_rate.
  std::optional<int> sample_rate;
  /// Speak whole sentences (default) or each text frame as it arrives.
  bool aggregate_sentences = true;
  /// Push TTSTextFrames for the spoken text, behind its audio.
  bool push_text_frames = true;
  /// Idle time after which a streaming context is considered finished.
  double stop_frame_timeout_s = 3.0;
  /// Consecutive contexts that may complete with no audio before the service is reported unable to do its
  /// job (0 disables the check).
  int max_consecutive_zero_audio_contexts = 3;
  /// Expressive conversation: perform the expression tags (`<<warm>>`, `[[laugh]]`, `^^word^^`) the
  /// LLM writes, as far as the service's expression adapter allows, and tell the LLM which tags to
  /// write. Off by default: tags are then spoken as written.
  bool expressive = false;
};

/// Base class for TTS services.
///
/// LLM text is aggregated into sentences, and each sentence is synthesized
/// with `run_tts()`. All of a response's audio, its TTSStartedFrame /
/// TTSStoppedFrame and the spoken TTSTextFrames go through an *audio
/// context*, so frames leave in order even when audio arrives asynchronously
/// (WebSocket services). An HTTP service pushes its audio from `run_tts()`
/// with `append_to_audio_context()`; a streaming one sends the text and
/// appends audio from its receive task, then calls `remove_audio_context()`
/// once the provider says the context is done.
///
/// Events: on_connected(), on_disconnected(), on_connection_error(std::string),
/// on_tts_request(std::string context_id, std::string text)
class TTSService : public AIService {
 public:
  TTSService(boost::json::object settings, TTSServiceOptions options, const char* type_name);
  ~TTSService() override;

  int sample_rate() const { return sample_rate_; }
  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override;

  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

  /// How this service performs expression tags. The default performs none; a service with
  /// expressive models overrides it, choosing by model or voice.
  virtual std::shared_ptr<BaseExpressionAdapter> get_expression_adapter();

  /// Synthesizes `text` into the audio context `context_id`.
  virtual Awaitable<void> run_tts(const std::string& text, const std::string& context_id) = 0;
  /// Asks a streaming service to finish the context (send remaining audio).
  /// The default completes it right away.
  virtual Awaitable<void> flush_audio(const std::string& context_id);
  /// Called when an interruption drops a context still producing audio.
  virtual Awaitable<void> on_audio_context_interrupted(const std::string& context_id) { co_return; }

  /// A service that works again starts counting silent contexts afresh.
  Awaitable<void> set_usable(bool is_usable) override;

  std::string create_context_id();
  bool audio_context_available(const std::string& context_id) const;
  /// Queues a frame (audio, text...) in a context, behind what's there.
  Awaitable<void> append_to_audio_context(const std::string& context_id, FramePtr frame);
  /// Convenience: wraps PCM in a TTSAudioRawFrame and appends it.
  Awaitable<void> append_audio(const std::string& context_id, std::string pcm);
  /// Marks the context complete; it is closed once its frames are out.
  Awaitable<void> remove_audio_context(const std::string& context_id);

 protected:
  bool is_own_settings_frame(const FramePtr& frame) const override { return is<TTSUpdateSettingsFrame>(frame); }
  Awaitable<void> speak_text(const std::string& text, const std::string& text_type, bool append_to_context,
                             bool interruptible = true);
  Awaitable<void> finish_turn();
  Awaitable<void> handle_interruption();
  /// For a service whose connection dropped: every open audio context is closed (audio already
  /// received still plays), and a turn in progress continues under a new context id.
  Awaitable<void> close_connection_contexts();

  TTSServiceOptions options_;
  int sample_rate_ = 0;

 private:
  struct AudioContext {
    std::string id;
    Queue<FramePtr> frames;  ///< nullptr marks the end.
    bool flushed = false;
    bool started = false;  ///< TTSStartedFrame pushed.
    bool append_to_context = true;
    bool received_audio = false;
    /// False for speech an interruption must not cut (an uninterruptible TTSSpeakFrame).
    bool interruptible = true;
    /// Whether the assistant aggregator is told to commit the spoken text once the context ends (a
    /// standalone TTSSpeakFrame, which no LLM response closes).
    bool push_assistant_aggregation = false;
    /// The first byte of a 16-bit sample split across two audio chunks, carried to the next.
    std::string carry;
  };
  // A frame to push, a context to drain, or an event to set once everything before it is out.
  using OutputItem = std::variant<FramePtr, std::shared_ptr<AudioContext>, std::shared_ptr<Event>>;

  Awaitable<void> enqueue_frame(FramePtr frame);
  std::shared_ptr<AudioContext> ensure_turn_context(bool append_to_context, bool interruptible);
  Awaitable<void> record_context_audio_outcome(const std::string& context_id, bool received_audio);
  Awaitable<void> output_task_handler();
  Awaitable<void> drain_context(std::shared_ptr<AudioContext> ctx);
  void start_output_task();
  Awaitable<void> wait_output_drained();

  ExpressionFormatter expression_formatter_;
  SimpleTextAggregator aggregator_;
  std::optional<std::string> turn_context_id_;
  bool llm_turn_active_ = false;  ///< Between LLMFullResponseStart and End.
  int consecutive_zero_audio_contexts_ = 0;
  std::map<std::string, std::shared_ptr<AudioContext>> contexts_;
  Queue<OutputItem> output_queue_;
  Task output_task_;
  std::shared_ptr<AudioContext> current_context_;
};

}  // namespace pipecat
