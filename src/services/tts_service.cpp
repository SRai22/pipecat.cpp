#include "pipecat/services/tts_service.hpp"

#include <algorithm>
#include <format>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

TTSService::TTSService(json::object settings, TTSServiceOptions options, const char* type_name)
    : AIService(std::move(settings), {.name = options.name}, type_name),
      options_(std::move(options)),
      expression_formatter_([this] { return get_expression_adapter(); }, type_name),
      aggregator_(options_.text_aggregator ? options_.text_aggregator
                                           : std::make_shared<SimpleTextAggregator>(
                                                 options_.aggregate_sentences ? TextType::SENTENCE : TextType::TOKEN)) {
  for (auto& [type, transform] : options_.text_transforms) add_text_transformer(std::move(transform), type);
  register_event_handler("on_connected");
  register_event_handler("on_disconnected");
  register_event_handler("on_connection_error");
  register_event_handler("on_tts_request");
}

TTSService::~TTSService() = default;

std::shared_ptr<BaseExpressionAdapter> TTSService::get_expression_adapter() {
  static const auto none = std::make_shared<BaseExpressionAdapter>();
  return none;
}

std::shared_ptr<ServiceMetadataFrame> TTSService::service_metadata_frame() {
  auto f = std::make_shared<TTSMetadataFrame>();
  f->service_name = name();
  if (options_.expressive) f->expression = expression_formatter_.capabilities();
  return f;
}

Awaitable<void> TTSService::start(std::shared_ptr<StartFrame> frame) {
  sample_rate_ = options_.sample_rate.value_or(frame->audio_out_sample_rate);
  co_return;
}

Awaitable<void> TTSService::cleanup() {
  co_await AIService::cleanup();
  if (output_task_) co_await cancel_task(std::exchange(output_task_, nullptr));
}

Awaitable<void> TTSService::set_usable(bool is_usable) {
  if (is_usable) consecutive_zero_audio_contexts_ = 0;
  co_await AIService::set_usable(is_usable);
}

std::string TTSService::create_context_id() { return std::format("{}-ctx-{}", name(), obj_id()); }

bool TTSService::audio_context_available(const std::string& context_id) const { return contexts_.contains(context_id); }

Awaitable<void> TTSService::append_to_audio_context(const std::string& context_id, FramePtr frame) {
  auto it = contexts_.find(context_id);
  if (it == contexts_.end()) co_return;  // Interrupted or already closed.
  auto& ctx = *it->second;
  if (auto* audio = frame_cast<TTSAudioRawFrame>(frame)) {
    // Whole 16-bit samples per frame: a split sample waits for the rest of it.
    audio->audio = ctx.carry + audio->audio;
    ctx.carry.clear();
    if (audio->audio.size() % 2) {
      ctx.carry = audio->audio.substr(audio->audio.size() - 1);
      audio->audio.pop_back();
    }
    if (audio->audio.empty()) co_return;
  }
  if (auto audio = std::dynamic_pointer_cast<TTSAudioRawFrame>(frame)) {
    queue_audio_with_words(ctx, std::move(audio));
    co_return;
  }
  queue_frame(ctx, std::move(frame));
}

void TTSService::queue_frame(AudioContext& ctx, FramePtr frame) {
  // Frames of uninterruptible speech survive an interruption too.
  frame->interruptible = frame->interruptible && ctx.interruptible;
  ctx.frames.put_nowait(std::move(frame));
}

void TTSService::queue_pending_words(AudioContext& ctx, size_t count) {
  for (; count > 0 && !ctx.pending_words.empty(); --count) {
    auto t = std::make_shared<TTSTextFrame>(std::move(ctx.pending_words.front().word), "word");
    ctx.pending_words.pop_front();
    t->context_id = ctx.id;
    t->will_be_spoken = true;
    t->includes_inter_frame_spaces = ctx.words_have_own_spaces;
    queue_frame(ctx, std::move(t));
  }
}

// Audio goes in whole unless a reported word starts inside it: then the audio is cut there and the word
// frame goes in between the halves.
void TTSService::queue_audio_with_words(AudioContext& ctx, std::shared_ptr<TTSAudioRawFrame> audio) {
  const size_t unit = 2 * static_cast<size_t>(std::max(audio->num_channels, 1));
  const double bytes_per_sec = static_cast<double>(audio->sample_rate) * unit;
  const double chunk_secs = audio->audio.size() / bytes_per_sec;
  size_t pos = 0;
  while (!ctx.pending_words.empty() && ctx.pending_words.front().start < ctx.audio_secs + chunk_secs) {
    double offset_secs = std::max(ctx.pending_words.front().start - ctx.audio_secs, 0.0);
    size_t cut = std::min(static_cast<size_t>(std::llround(offset_secs * bytes_per_sec)) / unit * unit, audio->audio.size());
    cut = std::max(cut, pos);
    if (cut > pos) {
      queue_frame(ctx, std::make_shared<TTSAudioRawFrame>(audio->audio.substr(pos, cut - pos), audio->sample_rate,
                                                          audio->num_channels, audio->context_id));
      pos = cut;
    }
    queue_pending_words(ctx, 1);
  }
  ctx.audio_secs += chunk_secs;
  if (pos == 0) {
    queue_frame(ctx, std::move(audio));
  } else if (pos < audio->audio.size()) {
    queue_frame(ctx, std::make_shared<TTSAudioRawFrame>(audio->audio.substr(pos), audio->sample_rate,
                                                        audio->num_channels, audio->context_id));
  }
}

double TTSService::audio_position(const std::string& context_id) const {
  auto it = contexts_.find(context_id);
  return it == contexts_.end() ? 0.0 : it->second->audio_secs;
}

Awaitable<void> TTSService::add_word_timestamps(const std::string& context_id, std::vector<WordTime> words,
                                                bool includes_inter_frame_spaces) {
  auto it = contexts_.find(context_id);
  if (it == contexts_.end()) co_return;  // Interrupted or already closed: stale words are dropped.
  auto& ctx = *it->second;
  ctx.words_have_own_spaces = includes_inter_frame_spaces;
  for (auto& w : words)
    if (!w.word.empty()) ctx.pending_words.push_back(std::move(w));
}

Awaitable<void> TTSService::append_audio(const std::string& context_id, std::string pcm) {
  if (pcm.empty()) co_return;
  co_await append_to_audio_context(context_id, std::make_shared<TTSAudioRawFrame>(std::move(pcm), sample_rate_, 1, context_id));
}

Awaitable<void> TTSService::remove_audio_context(const std::string& context_id) {
  auto it = contexts_.find(context_id);
  if (it == contexts_.end()) co_return;
  queue_pending_words(*it->second, it->second->pending_words.size());
  it->second->frames.put_nowait(nullptr);
}

Awaitable<void> TTSService::flush_audio(const std::string& context_id) { co_await remove_audio_context(context_id); }

void TTSService::start_output_task() {
  if (!output_task_) output_task_ = create_task(output_task_handler(), "tts_output");
}

Awaitable<void> TTSService::enqueue_frame(FramePtr frame) {
  output_queue_.put_nowait(std::move(frame));
  co_return;
}

Awaitable<void> TTSService::wait_output_drained() {
  if (!output_task_) co_return;
  auto ev = std::make_shared<Event>();
  output_queue_.put_nowait(ev);
  co_await ev->wait();
}

std::shared_ptr<TTSService::AudioContext> TTSService::ensure_turn_context(bool append_to_context, bool interruptible) {
  if (!turn_context_id_) turn_context_id_ = create_context_id();
  auto& ctx = contexts_[*turn_context_id_];
  if (!ctx) {
    ctx = std::make_shared<AudioContext>();
    ctx->id = *turn_context_id_;
    ctx->append_to_context = append_to_context;
    ctx->interruptible = interruptible;
    auto started = std::make_shared<TTSStartedFrame>(ctx->id);
    started->append_to_context = append_to_context;
    started->interruptible = interruptible;
    ctx->frames.put_nowait(started);
    ctx->started = true;
    output_queue_.put_nowait(ctx);
  }
  return ctx;
}

size_t TTSService::add_text_transformer(TextTransform transform, std::string text_type) {
  text_transforms_.push_back({next_transform_id_, std::move(text_type), std::move(transform)});
  return next_transform_id_++;
}

void TTSService::remove_text_transformer(size_t id) {
  std::erase_if(text_transforms_, [&](auto& entry) { return entry.id == id; });
}

Awaitable<std::optional<std::string>> TTSService::transform_text(std::string text, const std::string& text_type) {
  std::exception_ptr error;
  try {
    // A copy: a transform may add or remove transforms.
    for (auto entry : std::vector(text_transforms_))
      if (entry.text_type == text_type || entry.text_type == "*") text = co_await entry.transform(std::move(text), text_type);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    // Speaking the untransformed text is not safe: a transform may exist to remove something.
    co_await push_error("Error transforming text for TTS [" + text + "]: " + exception_message(error), error, false,
                        ErrorCategory::Application);
    co_return std::nullopt;
  }
  text = trim(text);
  if (text.empty()) co_return std::nullopt;
  co_return text;
}

Awaitable<void> TTSService::enqueue_skipped(const Aggregation& aggregation, bool append_to_context) {
  auto text = trim(aggregation.text);
  if (text.empty()) co_return;
  auto frame = std::make_shared<AggregatedTextFrame>(text, aggregation.type);
  frame->skip_tts = true;
  frame->raw_text = aggregation.full_match;
  frame->append_to_context = append_to_context;
  co_await enqueue_frame(frame);
}

Awaitable<void> TTSService::speak_aggregation(const Aggregation& aggregation, bool append_to_context) {
  co_await speak_text(aggregation.text, aggregation.type, append_to_context, true, aggregation.full_match);
}

Awaitable<void> TTSService::speak_text(const std::string& text, const std::string& text_type, bool append_to_context,
                                       bool interruptible, std::optional<std::string> raw_text) {
  auto prepared = trim(text);
  if (std::ranges::find(options_.skip_text_types, text_type) != options_.skip_text_types.end()) {
    // Not spoken, but the bot's output: it goes out in order with the speech around it.
    if (prepared.empty()) co_return;
    auto skipped = std::make_shared<TTSTextFrame>(prepared, text_type);
    skipped->skip_tts = true;
    skipped->raw_text = raw_text;
    skipped->append_to_context = append_to_context;
    skipped->interruptible = interruptible;
    co_await enqueue_frame(skipped);
    co_return;
  }
  std::string shown = prepared;
  if (options_.expressive && expression_formatter_.capabilities()) {
    // The service speaks the words in the markup it understands; clients are shown the words alone.
    auto segments = expression_formatter_.parse(text);
    shown = trim(ExpressionFormatter::shown_text(segments));
    prepared = expression_formatter_.format(segments);
  }
  if (prepared.empty()) co_return;
  if (!text_transforms_.empty()) {
    auto transformed = co_await transform_text(prepared, text_type);
    if (!transformed) co_return;
    prepared = std::move(*transformed);
  }
  auto ctx = ensure_turn_context(append_to_context, interruptible);
  auto context_id = ctx->id;
  if (!is_usable()) {
    // The context is still created, so the turn ends in order instead of stalling.
    logger::warning("{}: not usable, skipping TTS [{}]", name(), prepared);
    co_return;
  }
  logger::debug("{}: Generating TTS [{}]", name(), prepared);
  co_await call_event_handler("on_tts_request", context_id, prepared);
  co_await start_tts_usage_metrics(prepared);
  co_await start_ttfb_metrics();

  std::exception_ptr error;
  try {
    co_await run_tts(prepared, context_id);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await push_error("TTS error: " + exception_message(error), error);
  }

  if (options_.push_text_frames) {
    auto t = std::make_shared<TTSTextFrame>(shown, text_type);
    t->raw_text = raw_text;
    t->context_id = context_id;
    t->will_be_spoken = true;
    t->append_to_context = append_to_context;
    t->interruptible = interruptible;
    co_await append_to_audio_context(context_id, t);
  }
}

Awaitable<void> TTSService::finish_turn() {
  expression_formatter_.reset();
  if (!turn_context_id_) co_return;
  auto id = *std::exchange(turn_context_id_, std::nullopt);
  auto it = contexts_.find(id);
  if (it == contexts_.end() || it->second->flushed) co_return;
  it->second->flushed = true;
  // Nothing was sent for the context of an unusable service, so there is nothing to flush.
  if (is_usable()) {
    co_await flush_audio(id);
  } else {
    co_await remove_audio_context(id);
  }
}

Awaitable<void> TTSService::close_connection_contexts() {
  for (auto& [id, ctx] : std::map(contexts_)) {
    ctx->flushed = true;
    co_await remove_audio_context(id);
  }
  if (turn_context_id_) turn_context_id_ = create_context_id();
}

Awaitable<void> TTSService::handle_interruption() {
  // Uninterruptible speech keeps playing: only interruptible contexts and queued frames are dropped.
  bool playing_interruptible = !current_context_ || current_context_->interruptible;
  bool restart_output = false;
  if (output_task_ && playing_interruptible) {
    co_await cancel_task(std::exchange(output_task_, nullptr));
    restart_output = true;
  }
  for (auto& [id, ctx] : std::map(contexts_)) {
    if (!ctx->interruptible) continue;
    // A failing hook must not leave the other contexts, or the output task, unhandled.
    try {
      co_await on_audio_context_interrupted(id);
    } catch (...) {
      auto error = std::current_exception();
      if (is_cancellation(error)) std::rethrow_exception(error);
      logger::warning("{} on_audio_context_interrupted failed for {}: {}", name(), id, exception_message(error));
    }
    contexts_.erase(id);
  }
  std::vector<OutputItem> kept;
  for (auto& item : output_queue_.items()) {
    if (auto* f = std::get_if<FramePtr>(&item)) {
      if (!(*f)->interruptible) kept.push_back(item);
    } else if (auto* c = std::get_if<std::shared_ptr<AudioContext>>(&item)) {
      if (!(*c)->interruptible) kept.push_back(item);
    } else {
      kept.push_back(item);  // Events are set when reached, once the uninterruptible items ahead are out.
    }
  }
  output_queue_.clear();
  for (auto& item : kept) output_queue_.put_nowait(std::move(item));
  if (playing_interruptible) current_context_.reset();
  co_await aggregator_->handle_interruption();
  co_await skipped_aggregator_.handle_interruption();
  expression_formatter_.reset();
  turn_context_id_.reset();
  llm_turn_active_ = false;
  if (options_.pause_frame_processing && contexts_.empty()) co_await resume_processing_frames();
  if (restart_output || !output_task_) start_output_task();
}

Awaitable<void> TTSService::process_frame(FramePtr frame, FrameDirection direction) {
  // EndFrame: speak what's left and let the audio out before the service stops.
  if (is<EndFrame>(frame)) {
    if (auto rest = co_await aggregator_->flush()) co_await speak_aggregation(*rest, true);
    co_await finish_turn();
    co_await wait_output_drained();
    co_await AIService::process_frame(frame, direction);
    co_await push_frame(frame, direction);
    co_return;
  }

  co_await AIService::process_frame(frame, direction);

  auto* text = frame_cast<TextFrame>(frame);
  bool skip = text && text->skip_tts.value_or(false);
  if (auto* llm = frame_cast<LLMTextFrame>(frame); llm && skip) {
    // Not spoken, but still the bot's output: clients and the context get it as sentences, after the audio
    // already queued.
    skipped_append_to_context_ = llm->append_to_context;
    for (auto& aggregation : co_await skipped_aggregator_.aggregate(llm->text))
      co_await enqueue_skipped(aggregation, llm->append_to_context);
  } else if (auto* end = frame_cast<LLMFullResponseEndFrame>(frame); end && end->skip_tts.value_or(false)) {
    if (auto rest = co_await skipped_aggregator_.flush()) co_await enqueue_skipped(*rest, skipped_append_to_context_);
    co_await enqueue_frame(frame);
  } else if (auto* s = frame_cast<LLMFullResponseStartFrame>(frame); s && !s->skip_tts.value_or(false)) {
    co_await finish_turn();
    llm_turn_active_ = true;
    turn_context_id_ = create_context_id();
    co_await enqueue_frame(frame);
  } else if (auto* e = frame_cast<LLMFullResponseEndFrame>(frame); e && !e->skip_tts.value_or(false)) {
    auto rest = co_await aggregator_->flush();
    co_await stop_text_aggregation_metrics();
    if (rest) co_await speak_aggregation(*rest, true);
    co_await finish_turn();
    llm_turn_active_ = false;
    co_await enqueue_frame(frame);
    if (options_.pause_frame_processing && !contexts_.empty()) co_await pause_processing_frames();
  } else if (auto* speak = frame_cast<TTSSpeakFrame>(frame)) {
    // Spoken as a turn of its own, even in the middle of an LLM response.
    auto saved = std::exchange(turn_context_id_, std::nullopt);
    co_await speak_text(speak->text, speak->text_type, speak->append_to_context, speak->interruptible);
    // Inside an LLM response its end commits the text; on its own, the speech does once it is out.
    if (turn_context_id_ && speak->append_to_context && !saved)
      if (auto it = contexts_.find(*turn_context_id_); it != contexts_.end()) it->second->push_assistant_aggregation = true;
    co_await finish_turn();
    turn_context_id_ = saved;
  } else if (text && !skip && !is_any<TranscriptionFrame, InterimTranscriptionFrame, EagerTranscriptionFrame>(frame) &&
             !is<InputTextRawFrame>(frame)) {
    if (auto* agg = frame_cast<AggregatedTextFrame>(frame)) {
      co_await speak_text(agg->text, agg->text_type, agg->append_to_context);
      if (!llm_turn_active_) co_await finish_turn();
    } else {
      co_await start_text_aggregation_metrics();
      for (auto& aggregation : co_await aggregator_->aggregate(text->text)) {
        if (aggregation.type != TextType::TOKEN) co_await stop_text_aggregation_metrics();
        co_await speak_aggregation(aggregation, text->append_to_context);
        if (!llm_turn_active_) co_await finish_turn();
      }
    }
  } else if (is<InterruptionFrame>(frame)) {
    co_await handle_interruption();
    co_await push_frame(frame, direction);
  } else if (is<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
    start_output_task();
  } else if (auto* u = frame_cast<TTSUpdateSettingsFrame>(frame)) {
    if (u->service && u->service != this) co_await push_frame(frame, direction);
  } else if (is<CancelFrame>(frame) || is<SystemFrame>(frame) || direction == FrameDirection::Upstream) {
    co_await push_frame(frame, direction);
  } else {
    // Keep data and control frames in order with the audio ahead of them.
    co_await enqueue_frame(frame);
  }
}

Awaitable<void> TTSService::output_task_handler() {
  while (true) {
    auto item = co_await output_queue_.get();
    if (auto* f = std::get_if<FramePtr>(&item)) {
      co_await push_frame(*f);
    } else if (auto* ctx = std::get_if<std::shared_ptr<AudioContext>>(&item)) {
      co_await drain_context(*ctx);
    } else if (auto* ev = std::get_if<std::shared_ptr<Event>>(&item)) {
      (*ev)->set();
    }
  }
}

Awaitable<void> TTSService::drain_context(std::shared_ptr<AudioContext> ctx) {
  current_context_ = ctx;
  // Spoken text is queued as soon as it is sent for synthesis, often before its audio, and only belongs in
  // the context once audio shows it was spoken. Frames queued behind it wait too, to keep their order.
  std::vector<FramePtr> held;
  // Audio at another rate than the service's is converted as it plays, by one resampler per context so it
  // stays continuous across frames.
  std::unique_ptr<StreamResampler> resampler;
  int audio_rate = 0;
  auto push_resampler_tail = [&]() -> Awaitable<void> {
    if (!resampler) co_return;
    auto tail = resampler->flush();
    resampler.reset();
    audio_rate = 0;
    if (!tail.empty()) co_await push_frame(std::make_shared<TTSAudioRawFrame>(std::move(tail), sample_rate_, 1, ctx->id));
  };
  while (true) {
    FramePtr frame;
    bool timed_out = false;
    try {
      frame = co_await wait_for(ctx->frames.get(), Seconds(options_.stop_frame_timeout_s));
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    // Until the turn is flushed more sentences may come, however slow the LLM.
    if (timed_out) {
      if (!ctx->flushed && turn_context_id_ == ctx->id) continue;
      logger::debug("{}: context {} produced nothing for {}s, closing it", name(), ctx->id, options_.stop_frame_timeout_s);
      break;
    }
    if (!frame) break;
    bool is_audio = is<TTSAudioRawFrame>(frame);
    if (!ctx->received_audio && !is_audio && !is<TTSStoppedFrame>(frame) &&
        (is<TTSTextFrame>(frame) || !held.empty())) {
      held.push_back(std::move(frame));
      continue;
    }
    if (auto* audio = frame_cast<TTSAudioRawFrame>(frame)) {
      if (!ctx->received_audio) {
        ctx->received_audio = true;
        co_await stop_ttfb_metrics();
        for (auto& f : std::exchange(held, {})) co_await push_frame(f);
      }
      if (audio->sample_rate != audio_rate) {
        co_await push_resampler_tail();
        audio_rate = audio->sample_rate;
        if (audio->sample_rate != sample_rate_ && audio->num_channels == 1) {
          logger::debug("{}: resampling TTS audio from {} Hz to {} Hz", name(), audio->sample_rate, sample_rate_);
          resampler = std::make_unique<StreamResampler>();
        }
      }
      if (resampler) {
        audio->audio = resampler->resample(audio->audio, audio->sample_rate, sample_rate_);
        audio->sample_rate = sample_rate_;
        audio->num_frames = static_cast<int>(audio->audio.size() / 2);
        if (audio->audio.empty()) continue;  // The resampler holds it for the next chunk.
      }
      co_await process_ttfa_metrics(*audio);
    } else if (is<TTSStoppedFrame>(frame)) {
      co_await push_resampler_tail();
    }
    co_await push_frame(frame);
  }
  co_await push_resampler_tail();
  // Text of a context that produced no audio was never spoken: it is dropped, the rest pushed.
  std::string dropped;
  for (auto& f : held) {
    if (auto* t = frame_cast<TTSTextFrame>(f)) {
      dropped += t->text;
    } else {
      co_await push_frame(f);
    }
  }
  if (!dropped.empty())
    logger::warning("{} audio context {} produced no audio, not adding [{}] to the context", name(), ctx->id, dropped);
  if (ctx->started) {
    auto stopped = std::make_shared<TTSStoppedFrame>(ctx->id);
    stopped->interruptible = ctx->interruptible;
    co_await push_frame(stopped);
  }
  if (ctx->push_assistant_aggregation) {
    auto commit = std::make_shared<LLMAssistantPushAggregationFrame>();
    commit->interruptible = ctx->interruptible;
    co_await push_frame(commit);
  }
  auto context_id = ctx->id;
  bool received_audio = ctx->received_audio;
  contexts_.erase(context_id);
  current_context_.reset();
  if (options_.pause_frame_processing && contexts_.empty()) co_await resume_processing_frames();
  co_await record_context_audio_outcome(context_id, received_audio);
}

Awaitable<void> TTSService::record_context_audio_outcome(const std::string& context_id, bool received_audio) {
  if (received_audio) {
    consecutive_zero_audio_contexts_ = 0;
    co_return;
  }
  // An unusable service says nothing new with its silent contexts.
  if (!is_usable()) co_return;
  ++consecutive_zero_audio_contexts_;
  logger::warning("{} audio context {} completed with no audio ({} in a row)", name(), context_id,
                  consecutive_zero_audio_contexts_);
  if (options_.max_consecutive_zero_audio_contexts &&
      consecutive_zero_audio_contexts_ >= options_.max_consecutive_zero_audio_contexts) {
    co_await push_error(std::format("{} consecutive TTS contexts completed with no audio", consecutive_zero_audio_contexts_),
                        nullptr, false, std::nullopt, true);
  } else {
    // A single silent context says nothing about whether the service will speak again.
    co_await push_error(std::format("TTS context {} completed with no audio", context_id));
  }
}

}  // namespace pipecat
