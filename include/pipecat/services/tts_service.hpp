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
#include "pipecat/utils/text/simple_text_aggregator.hpp"
#include "pipecat/utils/text/text_transform.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct TTSServiceOptions {
  std::optional<std::string> name;
  /// Output rate; defaults to the pipeline's audio_out_sample_rate.
  std::optional<int> sample_rate;
  /// Speak whole sentences (default) or each text frame as it arrives. Ignored when `text_aggregator` is set.
  bool aggregate_sentences = true;
  /// Decides when LLM text is ready to speak. Defaults to a `SimpleTextAggregator` (sentences, or tokens
  /// without `aggregate_sentences`). Use a `SkipTagsAggregator` or `PatternPairAggregator` to keep
  /// tagged text together or to set patterns apart.
  std::shared_ptr<TextAggregator> text_aggregator;
  /// Aggregation types that are not spoken: the text goes out as a `TTSTextFrame` with `skip_tts` set,
  /// in order with the speech around it.
  std::vector<std::string> skip_text_types;
  /// Rewrites applied, in order, to the text sent to the synthesizer. The first of each pair is the text
  /// type it applies to, or "*" for all. The context and clients keep the text as the LLM wrote it.
  std::vector<std::pair<std::string, TextTransform>> text_transforms;
  /// Push TTSTextFrames for the spoken text, behind its audio.
  bool push_text_frames = true;
  /// Hold incoming frames after a response until its audio contexts have ended. For services whose audio
  /// does not say which request it answers, so one request's audio never overlaps the next.
  bool pause_frame_processing = false;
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

/// A word a provider reported: seconds from the start of the context's audio. `end` is not used for
/// placement; the word frame goes into the audio where the word starts.
struct WordTime {
  std::string word;
  double start = 0;
  std::optional<double> end;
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
  /// Adds a rewrite of text of `text_type` ("*" for all) sent to the synthesizer.
  /// Returns an id for `remove_text_transformer()`.
  size_t add_text_transformer(TextTransform transform, std::string text_type = "*");
  void remove_text_transformer(size_t id);

  /// Queues a frame (audio, text...) in a context, behind what's there.
  Awaitable<void> append_to_audio_context(const std::string& context_id, FramePtr frame);
  /// Convenience: wraps PCM in a TTSAudioRawFrame and appends it.
  Awaitable<void> append_audio(const std::string& context_id, std::string pcm);
  /// Reports the words of a context, timed from the start of its audio. Each becomes a TTSTextFrame
  /// ("word") placed in the audio where the word starts, so the output transport sends it as it plays.
  /// A word whose time has passed goes in where the audio is now; words still waiting when the context
  /// ends are placed at its end. `includes_inter_frame_spaces` is for words that carry their own spacing.
  Awaitable<void> add_word_timestamps(const std::string& context_id, std::vector<WordTime> words,
                                      bool includes_inter_frame_spaces = false);
  /// Seconds of audio queued in the context so far: where a word reported now, with a time relative to
  /// the audio about to be appended, starts in the context's audio. 0 for an unknown context.
  double audio_position(const std::string& context_id) const;
  /// Marks the context complete; it is closed once its frames are out.
  Awaitable<void> remove_audio_context(const std::string& context_id);

 protected:
  bool is_own_settings_frame(const FramePtr& frame) const override { return is<TTSUpdateSettingsFrame>(frame); }
  Awaitable<void> speak_text(const std::string& text, const std::string& text_type, bool append_to_context,
                             bool interruptible = true, std::optional<std::string> raw_text = std::nullopt);
  Awaitable<void> speak_aggregation(const Aggregation& aggregation, bool append_to_context);
  /// The text for the synthesizer: `text` through the transforms that apply to `text_type`. Nullopt when
  /// a transform failed (the error is pushed) or nothing is left to say.
  Awaitable<std::optional<std::string>> transform_text(std::string text, const std::string& text_type);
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
    /// Seconds of audio queued so far, and the reported words not yet placed in it.
    double audio_secs = 0;
    std::deque<WordTime> pending_words;
    bool words_have_own_spaces = false;
  };
  // A frame to push, a context to drain, or an event to set once everything before it is out.
  using OutputItem = std::variant<FramePtr, std::shared_ptr<AudioContext>, std::shared_ptr<Event>>;

  static void queue_frame(AudioContext& ctx, FramePtr frame);
  static void queue_pending_words(AudioContext& ctx, size_t count);
  void queue_audio_with_words(AudioContext& ctx, std::shared_ptr<TTSAudioRawFrame> audio);
  Awaitable<void> enqueue_frame(FramePtr frame);
  std::shared_ptr<AudioContext> ensure_turn_context(bool append_to_context, bool interruptible);
  Awaitable<void> record_context_audio_outcome(const std::string& context_id, bool received_audio);
  Awaitable<void> output_task_handler();
  Awaitable<void> drain_context(std::shared_ptr<AudioContext> ctx);
  void start_output_task();
  Awaitable<void> wait_output_drained();

  ExpressionFormatter expression_formatter_;
  struct TextTransformEntry {
    size_t id;
    std::string text_type;
    TextTransform transform;
  };
  std::shared_ptr<TextAggregator> aggregator_;
  /// Sentences of LLM text marked skip_tts. Separate from `aggregator_`, which may yield tokens.
  SimpleTextAggregator skipped_aggregator_{TextType::SENTENCE};
  bool skipped_append_to_context_ = true;
  Awaitable<void> enqueue_skipped(const Aggregation& aggregation, bool append_to_context);
  std::vector<TextTransformEntry> text_transforms_;
  size_t next_transform_id_ = 0;
  std::optional<std::string> turn_context_id_;
  bool llm_turn_active_ = false;  ///< Between LLMFullResponseStart and End.
  int consecutive_zero_audio_contexts_ = 0;
  std::map<std::string, std::shared_ptr<AudioContext>> contexts_;
  Queue<OutputItem> output_queue_;
  Task output_task_;
  std::shared_ptr<AudioContext> current_context_;
};

}  // namespace pipecat
