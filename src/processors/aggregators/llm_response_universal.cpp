#include "pipecat/processors/aggregators/llm_response_universal.hpp"

#include "pipecat/clocks/clocks.hpp"
#include "pipecat/processors/aggregators/async_tool_messages.hpp"
#include "pipecat/utils/image.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {
// Queued behind the text an interruption jumped ahead of, to close the interrupted turn.
struct AssistantTurnInterruptedFrame : ControlFrame {
  PIPECAT_FRAME_INLINE(AssistantTurnInterruptedFrame)
};
constexpr double SPEECH_ACTIVITY_PERIOD = 0.2;
double monotonic_secs() { return monotonic_ns() / 1e9; }
}  // namespace

//
// LLMContextAggregator
//

LLMContextAggregator::LLMContextAggregator(LLMContextPtr context, std::string role, const char* type_name)
    : FrameProcessor({}, type_name), context_(std::move(context)), role_(std::move(role)) {}

Awaitable<std::shared_ptr<LLMContextFrame>> LLMContextAggregator::push_context_frame(FrameDirection direction) {
  auto frame = std::make_shared<LLMContextFrame>(context_);
  co_await push_frame(frame, direction);
  co_return frame;
}

Awaitable<void> LLMContextAggregator::reset() {
  aggregation_.clear();
  co_return;
}

//
// LLMUserAggregator
//

LLMUserAggregator::LLMUserAggregator(LLMContextPtr context, LLMUserAggregatorParams params)
    : LLMContextAggregator(std::move(context), "user", "LLMUserAggregator"),
      params_(std::move(params)),
      controller_(std::make_unique<UserTurnController>(params_.user_turn_strategies, params_.user_turn_stop_timeout)) {
  controller_->set_listener(this);
  idle_controller_ = std::make_unique<UserIdleController>(params_.user_idle_timeout, params_.user_waiting_timeout);
  idle_controller_->add_event_handler("on_user_turn_idle", [this]() -> Awaitable<void> {
    co_await broadcast_frame([this]() -> FramePtr {
      auto f = std::make_shared<UserTurnIdleFrame>();
      f->quiet_secs = idle_controller_->quiet_secs();
      return f;
    });
    co_await call_event_handler("on_user_turn_idle");
  });
  idle_controller_->add_event_handler("on_user_waiting", [this]() -> Awaitable<void> {
    co_await broadcast_frame([this]() -> FramePtr {
      auto f = std::make_shared<UserWaitingFrame>();
      f->quiet_secs = idle_controller_->quiet_secs();
      return f;
    });
    co_await call_event_handler("on_user_waiting");
  });
  register_event_handler("on_user_turn_started");
  register_event_handler("on_user_turn_inference_triggered");
  register_event_handler("on_user_turn_stopped");
  register_event_handler("on_user_turn_stop_timeout");
  register_event_handler("on_user_turn_idle");
  register_event_handler("on_user_waiting");
  register_event_handler("on_user_turn_message_added");
  register_event_handler("on_user_backchannel");
  register_event_handler("on_user_mute_started");
  register_event_handler("on_user_mute_stopped");
}

LLMUserAggregator::~LLMUserAggregator() = default;

Awaitable<void> LLMUserAggregator::setup(const FrameProcessorSetup& setup) {
  co_await LLMContextAggregator::setup(setup);
  if (params_.vad_analyzer) params_.vad_analyzer->set_sample_rate(setup.audio_in_sample_rate);
  co_await controller_->setup(setup);
  co_await idle_controller_->setup(setup);
  for (auto& s : params_.user_mute_strategies) co_await s->setup(setup);
}

Awaitable<void> LLMUserAggregator::cleanup() {
  co_await LLMContextAggregator::cleanup();
  co_await stop_controllers();
  co_await controller_->cleanup();
  co_await idle_controller_->cleanup();
  if (params_.vad_analyzer) co_await params_.vad_analyzer->cleanup();
}

Awaitable<void> LLMUserAggregator::start_controllers() {
  if (params_.vad_analyzer) {
    co_await broadcast_frame([this]() -> FramePtr {
      auto f = std::make_shared<SpeechControlParamsFrame>();
      f->vad_params = params_.vad_analyzer->params();
      return f;
    });
    last_audio_time_ = monotonic_secs();
    if (params_.audio_idle_timeout > 0 && !audio_idle_task_)
      audio_idle_task_ = create_task(audio_idle_handler(), "audio_idle");
  }
  co_await controller_->start();
}

Awaitable<void> LLMUserAggregator::stop_controllers() {
  if (audio_idle_task_) co_await cancel_task(std::exchange(audio_idle_task_, nullptr));
  co_await idle_controller_->stop();
  co_await controller_->stop();
}

Awaitable<void> LLMUserAggregator::process_frame(FramePtr frame, FrameDirection direction) {
  co_await LLMContextAggregator::process_frame(frame, direction);

  if (co_await maybe_mute_frame(frame)) co_return;

  if (is<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await start_controllers();
  } else if (is<EndFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await maybe_emit_user_turn_stopped(true);
    co_await stop_controllers();
  } else if (is<CancelFrame>(frame)) {
    co_await maybe_emit_user_turn_stopped(true);
    co_await stop_controllers();
    co_await push_frame(frame, direction);
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    if (params_.expressive && t->perception && !t->perception->empty()) {
      perception_ = merge_perception(perception_, *t->perception);
      turn_perception_ = merge_perception(turn_perception_, *t->perception);
    }
    if (!trim(t->text).empty()) {
      if (user_turn_start_timestamp_.empty()) user_turn_start_timestamp_ = time_now_iso8601();
      aggregation_.push_back({t->text, t->includes_inter_frame_spaces});
    }
  } else if (is_any<InterimTranscriptionFrame, TranslationFrame, EagerTranscriptionFrame>(frame)) {
    // Consumed: only final transcriptions make it into the context.
  } else if (is<LLMRunFrame>(frame)) {
    co_await push_context_frame();
  } else if (auto* a = frame_cast<LLMMessagesAppendFrame>(frame)) {
    add_messages(a->messages);
    if (a->run_llm.value_or(false)) co_await push_context_frame();
  } else if (auto* u = frame_cast<LLMMessagesUpdateFrame>(frame)) {
    set_messages(u->messages);
    if (u->run_llm.value_or(false)) co_await push_context_frame();
  } else if (auto* tr = frame_cast<LLMMessagesTransformFrame>(frame)) {
    if (tr->transform) context_->transform_messages(tr->transform);
    if (tr->run_llm.value_or(false)) co_await push_context_frame();
  } else if (auto* st = frame_cast<LLMSetToolsFrame>(frame)) {
    set_tools(st->tools);
    co_await push_frame(frame, direction);
  } else if (auto* tc = frame_cast<LLMSetToolChoiceFrame>(frame)) {
    set_tool_choice(tc->tool_choice);
  } else if (auto* bc = frame_cast<UserBackchannelFrame>(frame)) {
    co_await call_event_handler("on_user_backchannel", UserBackchannelMessage{bc->text, bc->timestamp, bc->user_id});
    co_await push_frame(frame, direction);
  } else if (is<ProposedUserStartedSpeakingFrame>(frame)) {
    if (!controller_->resolves_proposed_turn_start_frames()) co_await push_frame(frame, direction);
  } else if (is<ProposedUserStoppedSpeakingFrame>(frame)) {
    if (!controller_->resolves_proposed_turn_stop_frames()) co_await push_frame(frame, direction);
  } else if (auto* v = frame_cast<VADParamsUpdateFrame>(frame)) {
    if (params_.vad_analyzer) {
      params_.vad_analyzer->set_params(v->params);
      auto p = v->params;
      co_await broadcast_frame([p]() -> FramePtr {
        auto f = std::make_shared<SpeechControlParamsFrame>();
        f->vad_params = p;
        return f;
      });
    } else {
      co_await push_frame(frame, direction);
    }
  } else {
    co_await push_frame(frame, direction);
  }

  if (params_.vad_analyzer) {
    if (auto* audio = frame_cast<InputAudioRawFrame>(frame)) co_await handle_audio(*audio);
  }
  co_await controller_->process_frame(frame);

  co_await idle_controller_->process_frame(frame);
}

Awaitable<void> LLMUserAggregator::handle_audio(const AudioRawFrame& audio) {
  last_audio_time_ = monotonic_secs();
  auto state = params_.vad_analyzer->analyze_audio(audio.audio);
  if (state != vad_state_ && state != VADState::Starting && state != VADState::Stopping) {
    vad_state_ = state;
    if (state == VADState::Speaking) {
      double secs = params_.vad_analyzer->params().start_secs;
      co_await queued_broadcast_frame([secs]() -> FramePtr { return std::make_shared<VADUserStartedSpeakingFrame>(secs); });
    } else if (state == VADState::Quiet) {
      double secs = params_.vad_analyzer->params().stop_secs;
      co_await queued_broadcast_frame([secs]() -> FramePtr { return std::make_shared<VADUserStoppedSpeakingFrame>(secs); });
    }
  }
  if (vad_state_ == VADState::Speaking && unix_time() - speech_activity_time_ >= SPEECH_ACTIVITY_PERIOD) {
    speech_activity_time_ = unix_time();
    co_await queued_broadcast_frame([]() -> FramePtr { return std::make_shared<UserSpeakingFrame>(); });
  }
}

Awaitable<void> LLMUserAggregator::audio_idle_handler() {
  // A mic muted mid-speech stops the audio; without this the turn would never end.
  while (true) {
    double remaining = last_audio_time_ + params_.audio_idle_timeout - monotonic_secs();
    if (remaining > 0) {
      co_await sleep(Seconds(remaining));
      continue;
    }
    if (vad_state_ == VADState::Speaking) {
      logger::warning("{}: no audio received while speaking, forcing speech stop", name());
      vad_state_ = VADState::Quiet;
      double secs = params_.vad_analyzer->params().stop_secs;
      co_await queued_broadcast_frame([secs]() -> FramePtr { return std::make_shared<VADUserStoppedSpeakingFrame>(secs); });
    }
    co_await sleep(Seconds(params_.audio_idle_timeout));
  }
}

Awaitable<bool> LLMUserAggregator::maybe_mute_frame(const FramePtr& frame) {
  // Lifecycle frames are never muted and never change the mute state, so a
  // mute broadcast can't reach downstream processors before StartFrame does.
  if (is_any<StartFrame, EndFrame, CancelFrame>(frame)) co_return false;

  bool mute_frame =
      user_is_muted_ &&
      is_any<InterruptionFrame, VADUserStartedSpeakingFrame, VADUserStoppedSpeakingFrame,
             ProposedUserStartedSpeakingFrame, ProposedUserStoppedSpeakingFrame, UserStartedSpeakingFrame,
             UserStoppedSpeakingFrame, InputAudioRawFrame, InterimTranscriptionFrame, TranscriptionFrame,
             EagerTranscriptionFrame, UserBackchannelFrame>(frame);

  bool mute_next = false;
  for (auto& s : params_.user_mute_strategies) mute_next |= co_await s->process_frame(frame);

  if (mute_next != user_is_muted_) {
    logger::debug("{}: user is now {}", name(), mute_next ? "muted" : "unmuted");
    user_is_muted_ = mute_next;
    if (user_is_muted_) {
      co_await call_event_handler("on_user_mute_started");
      co_await broadcast_frame<UserMuteStartedFrame>();
    } else {
      co_await call_event_handler("on_user_mute_stopped");
      co_await broadcast_frame<UserMuteStoppedFrame>();
    }
  }
  co_return mute_frame;
}

Awaitable<void> LLMUserAggregator::queued_broadcast_frame(std::function<FramePtr()> make) {
  // Queued to ourselves so it goes through process_frame (and the turn
  // controller) and on downstream; the upstream copy is pushed directly.
  auto down = make();
  auto up = make();
  down->broadcast_sibling_id = up->id;
  up->broadcast_sibling_id = down->id;
  co_await queue_frame(down);
  co_await push_frame(up, FrameDirection::Upstream);
}

Awaitable<void> LLMUserAggregator::reset() {
  co_await LLMContextAggregator::reset();
  perception_.reset();
}

Awaitable<std::string> LLMUserAggregator::push_aggregation() { co_return co_await push_aggregation_impl(true); }

Awaitable<std::string> LLMUserAggregator::push_aggregation_impl(bool run_llm) {
  if (aggregation_.empty()) {
    // The user spoke again and said nothing new, voiding the answer to the words already
    // written: recover it like an empty turn that interrupted the bot.
    if (run_llm && user_turn_answer_voided_) {
      user_turn_answer_voided_ = false;
      co_await maybe_recover_empty_user_turn(true, true);
    }
    co_return std::string();
  }
  auto aggregation = aggregation_string();
  auto perception = perception_;
  auto content = perception ? format_perception(*perception) + " " + aggregation : aggregation;
  co_await reset();
  context_->add_message({{"role", role_}, {"content", content}});
  auto ts = user_turn_start_timestamp_;
  co_await broadcast_frame([&]() -> FramePtr {
    auto f = std::make_shared<LLMContextUserTurnFrame>();
    f->text = aggregation;
    f->timestamp = ts;
    f->perception = perception;
    return f;
  });
  if (run_llm) co_await trigger_llm_run();
  co_await call_event_handler("on_user_turn_message_added", UserTurnMessageAddedMessage{aggregation, ts});
  co_return aggregation;
}

Awaitable<void> LLMUserAggregator::trigger_llm_run() {
  user_turn_answer_voided_ = false;
  auto frame = co_await push_context_frame();
  // A stop strategy that waits for the inference waits for this one.
  co_await controller_->process_frame(frame);
}

Awaitable<bool> LLMUserAggregator::maybe_recover_empty_user_turn(bool interrupted_bot, bool turn_inference) {
  auto& config = params_.empty_user_turn;
  if (!config) co_return false;
  auto& prompt = interrupted_bot ? config->interrupted_prompt : config->idle_prompt;
  if (!prompt || prompt->empty()) co_return false;
  if (consecutive_empty_recoveries_ >= config->max_consecutive_recoveries) {
    logger::debug("{}: Empty user turn left unanswered (too many in a row)", name());
    co_return false;
  }
  // A pending function call result runs the LLM itself, and a muted user shouldn't be prompted to speak.
  if (user_is_muted_ || idle_controller_->function_calls_in_progress()) co_return false;
  logger::debug("{}: Empty user turn ({}), running LLM", name(), interrupted_bot ? "interrupted" : "idle");
  ++consecutive_empty_recoveries_;
  context_->add_message(json::object{{"role", "developer"}, {"content", *prompt}});
  if (turn_inference) {
    co_await trigger_llm_run();
  } else {
    co_await push_context_frame();
  }
  co_return true;
}

Awaitable<void> LLMUserAggregator::maybe_emit_user_turn_stopped(bool on_session_end, bool run_llm) {
  // Like an empty turn, a voided answer isn't recovered when the session ends.
  if (on_session_end) user_turn_answer_voided_ = false;
  auto segment = co_await push_aggregation_impl(run_llm);
  auto full = std::exchange(full_user_turn_aggregation_, std::nullopt);
  std::optional<std::string> content;
  if (!segment.empty() && full) {
    content = trim(*full + " " + segment);
  } else if (full) {
    content = full;
  } else if (!segment.empty()) {
    content = segment;
  }
  if (!on_session_end || content) {
    co_await call_event_handler("on_user_turn_stopped", UserTurnStoppedMessage{content, user_turn_start_timestamp_,
                                                                               std::exchange(turn_perception_, std::nullopt)});
    user_turn_start_timestamp_.clear();
  }
  bool interrupted_bot = std::exchange(user_turn_interrupted_bot_, false);
  if (content) {
    consecutive_empty_recoveries_ = 0;
  } else if (!on_session_end) {
    // An empty turn doesn't run the LLM, so the bot stays silent unless a recovery runs it.
    // Without one, restart the idle timer, which this turn's start cancelled.
    if (!co_await maybe_recover_empty_user_turn(interrupted_bot)) co_await idle_controller_->wait_for_user();
  }
}

Awaitable<void> LLMUserAggregator::on_controller_push_frame(FramePtr frame, FrameDirection direction) {
  co_await queue_frame(std::move(frame), direction);
}

Awaitable<void> LLMUserAggregator::on_controller_broadcast_frame(std::function<FramePtr()> make) {
  co_await queued_broadcast_frame(std::move(make));
}

Awaitable<void> LLMUserAggregator::on_user_turn_started(BaseUserTurnStartStrategy* strategy, UserTurnStartedParams params) {
  logger::debug("{}: User started speaking (strategy: {})", name(), strategy ? strategy->name() : "None");
  user_turn_start_timestamp_ = time_now_iso8601();
  full_user_turn_aggregation_.reset();
  user_turn_answer_voided_ = false;
  // Unless the bot is waiting for the user, it's thinking, speaking or running a function
  // call, and the interruption below cancels that.
  user_turn_interrupted_bot_ = params.enable_interruptions && !idle_controller_->waiting_for_user();
  if (params.enable_user_speaking_frames) co_await broadcast_frame<UserStartedSpeakingFrame>();
  co_await idle_controller_->process_frame(std::make_shared<UserStartedSpeakingFrame>());
  if (params.enable_interruptions) co_await broadcast_interruption();
  co_await call_event_handler("on_user_turn_started");
}

Awaitable<void> LLMUserAggregator::on_user_turn_inference_triggered(BaseUserTurnStopStrategy* strategy,
                                                                   std::optional<UserTurnSpeculation> speculation) {
  if (speculation) {
    logger::debug("{}: User turn inference triggered speculatively (strategy: {})", name(),
                  strategy ? strategy->name() : "None");
    co_await run_speculative_inference(*speculation);
    co_await call_event_handler("on_user_turn_inference_triggered");
    co_return;
  }
  logger::debug("{}: User turn inference triggered (strategy: {})", name(), strategy ? strategy->name() : "None");
  auto segment = co_await push_aggregation();
  if (!segment.empty())
    full_user_turn_aggregation_ = full_user_turn_aggregation_ ? trim(*full_user_turn_aggregation_ + " " + segment) : segment;
  co_await call_event_handler("on_user_turn_inference_triggered");
}

Awaitable<void> LLMUserAggregator::run_speculative_inference(const UserTurnSpeculation& speculation) {
  // The turn is still open, so the context must not record it: the inference runs on a
  // provisional copy carrying the speculated turn, while the aggregation keeps accumulating
  // for whenever the turn does end. The response is held downstream until the turn is confirmed.
  // The turn frame is queued ahead of the inference, so it passes the LLM before the response is held.
  auto ts = user_turn_start_timestamp_;
  co_await broadcast_frame([&]() -> FramePtr {
    auto f = std::make_shared<LLMContextUserTurnFrame>();
    f->text = speculation.text;
    f->timestamp = ts;
    f->speculation = true;
    return f;
  });
  auto messages = context_->messages();
  messages.push_back(json::object{{"role", role_}, {"content", speculation.text}});
  auto frame = std::make_shared<LLMContextFrame>(
      std::make_shared<LLMContext>(std::move(messages), context_->tools(), context_->tool_choice()));
  frame->speculation = true;
  co_await push_frame(frame);
  // A stop strategy that waits for the inference decides on this one too.
  co_await controller_->process_frame(frame);
}

Awaitable<void> LLMUserAggregator::on_user_turn_speculation_cancelled() {
  // Broadcast rather than queued, so it reaches a downstream gate ahead of the turn end that
  // follows it; queued, it would arrive after, and the gate would release the response.
  co_await broadcast_frame<UserTurnResponseCancelFrame>();
}

Awaitable<void> LLMUserAggregator::on_user_turn_stopped(BaseUserTurnStopStrategy* strategy, UserTurnStoppedParams params) {
  logger::debug("{}: User stopped speaking (strategy: {})", name(), strategy ? strategy->name() : "None");
  if (params.enable_user_speaking_frames) co_await broadcast_frame<UserStoppedSpeakingFrame>();
  co_await idle_controller_->process_frame(std::make_shared<UserStoppedSpeakingFrame>());
  // A turn end that confirms a speculation has its response already: only the context
  // write is left, and running inference again would answer the turn twice.
  co_await maybe_emit_user_turn_stopped(false, !params.confirms_speculation);
}

Awaitable<void> LLMUserAggregator::on_user_turn_resumed(UserTurnResumedParams params) {
  if (!params.inference_triggered) co_return;
  // The user kept talking after the response started: void it.
  if (params.enable_interruptions) {
    co_await broadcast_interruption();
    // An answer ran only if the turn's words were written for it.
    user_turn_answer_voided_ = full_user_turn_aggregation_ && !full_user_turn_aggregation_->empty();
  } else {
    co_await broadcast_frame<UserTurnResponseCancelFrame>();
  }
}

Awaitable<void> LLMUserAggregator::on_user_turn_stop_timeout() { co_await call_event_handler("on_user_turn_stop_timeout"); }

Awaitable<void> LLMUserAggregator::on_reset_aggregation(BaseUserTurnStartStrategy* strategy) {
  logger::debug("{}: Resetting aggregation (strategy: {})", name(), strategy ? strategy->name() : "None");
  co_await reset();
  turn_perception_.reset();
}

//
// LLMAssistantAggregator
//

LLMAssistantAggregator::LLMAssistantAggregator(LLMContextPtr context, LLMAssistantAggregatorParams params)
    : LLMContextAggregator(std::move(context), "assistant", "LLMAssistantAggregator"),
      // Always created, so a manually pushed LLMSummarizeContextFrame is handled.
      summarizer_(std::make_unique<LLMContextSummarizer>(context_, std::move(params.auto_context_summarization_config),
                                                         params.enable_auto_context_summarization)) {
  register_event_handler("on_assistant_turn_started");
  register_event_handler("on_assistant_turn_stopped");
  register_event_handler("on_assistant_backchannel");
  register_event_handler("on_summary_applied");
  // The summarizer asks the LLM service, which sits upstream of the aggregator.
  summarizer_->add_event_handler("on_request_summarization",
                                 [this](std::shared_ptr<LLMContextSummaryRequestFrame> request) -> Awaitable<void> {
                                   co_await push_frame(request, FrameDirection::Upstream);
                                 });
  summarizer_->add_event_handler("on_summary_applied", [this](SummaryAppliedEvent event) -> Awaitable<void> {
    co_await call_event_handler("on_summary_applied", event);
  });
}

Awaitable<void> LLMAssistantAggregator::setup(const FrameProcessorSetup& setup) {
  co_await LLMContextAggregator::setup(setup);
  co_await summarizer_->setup(setup);
}

Awaitable<void> LLMAssistantAggregator::cleanup() {
  co_await LLMContextAggregator::cleanup();
  co_await summarizer_->cleanup();
}

Awaitable<void> LLMAssistantAggregator::process_frame(FramePtr frame, FrameDirection direction) {
  co_await LLMContextAggregator::process_frame(frame, direction);
  co_await summarizer_->process_frame(frame);

  if (is<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
  } else if (is<InterruptionFrame>(frame)) {
    // The context push waiting for the bot to stop belongs to the cancelled response.
    push_context_on_bot_stopped_speaking_ = false;
    if (assistant_turn_start_timestamp_.empty()) {
      co_await reset();
    } else {
      // The interruption jumps ahead of text already queued, which the user heard. Close the turn
      // from a frame queued behind that text, so it joins the turn first.
      assistant_turn_interrupted_ = true;
      co_await queue_frame(std::make_shared<AssistantTurnInterruptedFrame>());
    }
    co_await push_frame(frame, direction);
  } else if (is<AssistantTurnInterruptedFrame>(frame)) {
    // The turn's own end frame may already have closed it.
    if (assistant_turn_interrupted_) {
      co_await trigger_assistant_turn_stopped(true);
      co_await reset();
    }
  } else if (is_any<EndFrame, CancelFrame>(frame)) {
    co_await trigger_assistant_turn_stopped(is<CancelFrame>(frame));
    for (auto& t : context_updated_tasks_) co_await cancel_task(t);
    context_updated_tasks_.clear();
    co_await push_frame(frame, direction);
  } else if (is<LLMAssistantPushAggregationFrame>(frame)) {
    co_await trigger_assistant_turn_stopped();
  } else if (auto* tts = frame_cast<TTSStartedFrame>(frame)) {
    if (tts->append_to_context && assistant_turn_start_timestamp_.empty()) co_await trigger_assistant_turn_started();
    co_await push_frame(frame, direction);
  } else if (is<LLMFullResponseStartFrame>(frame)) {
    context_push_owed_ = false;
    co_await trigger_assistant_turn_started();
  } else if (is<LLMFullResponseEndFrame>(frame)) {
    co_await trigger_assistant_turn_stopped();
  } else if (auto* text = frame_cast<TextFrame>(frame)) {
    co_await handle_text(*text);
  } else if (auto* marker = frame_cast<LLMMarkerFrame>(frame)) {
    co_await handle_marker_frame(*marker);
  } else if (auto* response = frame_cast<LLMMarkerResponseFrame>(frame)) {
    // A reply dropped as silent records nothing; what the aggregation holds is a turn-completion
    // marker pushed before the silent mark after it was read.
    if (response->kind == "silent") aggregation_.clear();
    co_await push_frame(frame, direction);
  } else if (is<LLMRunFrame>(frame)) {
    co_await push_context_frame(FrameDirection::Upstream);
  } else if (auto* a = frame_cast<LLMMessagesAppendFrame>(frame)) {
    // Treated like a function call result that runs the LLM: held while the bot speaks, owed while the user
    // speaks, and bundled with the appends and results queued behind it. Run at once, a message appended
    // mid-sentence runs the model on a context that lacks the answer in progress.
    add_messages(a->messages);
    if (a->run_llm.value_or(false)) context_push_owed_ = true;
    if (context_push_owed_ && !user_speaking_) {
      co_await maybe_push_context();
    } else if (context_push_owed_) {
      logger::debug("{}: User is speaking - context frame push owed until the turn ends.", name());
    }
  } else if (auto* u = frame_cast<LLMMessagesUpdateFrame>(frame)) {
    set_messages(u->messages);
    if (u->run_llm.value_or(false)) co_await push_context_frame(FrameDirection::Upstream);
  } else if (auto* tr = frame_cast<LLMMessagesTransformFrame>(frame)) {
    if (tr->transform) context_->transform_messages(tr->transform);
    if (tr->run_llm.value_or(false)) co_await push_context_frame(FrameDirection::Upstream);
  } else if (auto* st = frame_cast<LLMSetToolsFrame>(frame)) {
    set_tools(st->tools);
  } else if (auto* tc = frame_cast<LLMSetToolChoiceFrame>(frame)) {
    set_tool_choice(tc->tool_choice);
  } else if (auto* fs = frame_cast<FunctionCallsStartedFrame>(frame)) {
    for (auto& c : fs->function_calls) function_calls_in_progress_[c.tool_call_id] = nullptr;
  } else if (auto* ip = frame_cast<FunctionCallInProgressFrame>(frame)) {
    co_await handle_function_call_in_progress(*ip);
  } else if (auto* res = frame_cast<FunctionCallResultFrame>(frame)) {
    co_await handle_function_call_result(*res);
  } else if (auto* fc = frame_cast<FunctionCallCancelFrame>(frame)) {
    co_await handle_function_call_cancel(*fc);
  } else if (auto img = frame_ptr_cast<UserImageRawFrame>(frame)) {
    co_await handle_user_image_frame(img);
  } else if (auto* file = frame_cast<UserFileRawFrame>(frame)) {
    co_await handle_user_file_frame(*file);
  } else {
    if (is<UserStartedSpeakingFrame>(frame)) user_speaking_ = true;
    if (is<UserStoppedSpeakingFrame>(frame)) user_speaking_ = false;
    if (is<BotStartedSpeakingFrame>(frame)) bot_speaking_ = true;
    bool bot_stopped = is<BotStoppedSpeakingFrame>(frame);
    if (bot_stopped) bot_speaking_ = false;
    co_await push_frame(frame, direction);
    if (bot_stopped && push_context_on_bot_stopped_speaking_ && !user_speaking_) {
      logger::debug("{}: Bot stopped speaking - pushing deferred context frame!", name());
      push_context_on_bot_stopped_speaking_ = false;
      context_push_owed_ = false;
      co_await push_context_frame(FrameDirection::Upstream);
    }
  }
}

Awaitable<void> LLMAssistantAggregator::handle_text(const TextFrame& frame) {
  // Transcriptions are the user's words, not the assistant's.
  if (dynamic_cast<const TranscriptionFrame*>(&frame) || dynamic_cast<const InterimTranscriptionFrame*>(&frame) ||
      dynamic_cast<const TranslationFrame*>(&frame) || dynamic_cast<const EagerTranscriptionFrame*>(&frame))
    co_return;
  // Reported once, by the segment the TTS will speak, not by the TTSTextFrame that follows it.
  if (auto* agg = dynamic_cast<const AggregatedTextFrame*>(&frame);
      agg && !dynamic_cast<const TTSTextFrame*>(agg) && agg->text_type == TextType::BACKCHANNEL && agg->will_be_spoken)
    co_await call_event_handler("on_assistant_backchannel", AssistantBackchannelMessage{agg->text, time_now_iso8601()});
  if (!frame.append_to_context) co_return;
  std::string text = frame.text;
  if (auto* agg = dynamic_cast<const AggregatedTextFrame*>(&frame); agg && agg->raw_text) text = *agg->raw_text;
  if (text.empty()) co_return;
  aggregation_.push_back({text, frame.includes_inter_frame_spaces});
}

Awaitable<void> LLMAssistantAggregator::handle_marker_frame(const LLMMarkerFrame& frame) {
  seen_turn_markers_.insert(frame.marker);
  if (frame.append_to_context_immediately) {
    // The marker is the whole assistant turn (an incomplete-turn signal): a message of its own.
    context_->add_message({{"role", "assistant"}, {"content", frame.marker}});
    co_await push_context_frame();
    auto ts = std::make_shared<LLMContextAssistantTimestampFrame>();
    ts->timestamp = time_now_iso8601();
    co_await push_frame(ts);
    co_return;
  }
  // Part of the response in progress: written with its text as one message, "<marker> <response>".
  aggregation_.push_back({frame.marker, false});
}

std::string LLMAssistantAggregator::strip_turn_completion_markers(std::string text) const {
  bool found = false;
  for (auto& marker : seen_turn_markers_) {
    if (marker.empty()) continue;
    for (size_t at = 0; (at = text.find(marker, at)) != std::string::npos;) {
      text.erase(at, marker.size());
      found = true;
    }
  }
  return found ? trim(text) : text;
}

Awaitable<std::string> LLMAssistantAggregator::push_aggregation() {
  if (aggregation_.empty()) co_return std::string();
  auto aggregation = aggregation_string();
  co_await reset();
  context_->add_message({{"role", "assistant"}, {"content", aggregation}});
  co_await push_context_frame();
  auto ts = std::make_shared<LLMContextAssistantTimestampFrame>();
  ts->timestamp = time_now_iso8601();
  co_await push_frame(ts);
  co_return aggregation;
}

Awaitable<void> LLMAssistantAggregator::trigger_assistant_turn_started() {
  assistant_turn_start_timestamp_ = time_now_iso8601();
  co_await call_event_handler("on_assistant_turn_started");
}

Awaitable<void> LLMAssistantAggregator::trigger_assistant_turn_stopped(bool interrupted) {
  if (assistant_turn_start_timestamp_.empty()) co_return;
  interrupted = interrupted || assistant_turn_interrupted_;
  assistant_turn_interrupted_ = false;
  auto aggregation = strip_turn_completion_markers(co_await push_aggregation());
  auto ts = assistant_turn_start_timestamp_;
  co_await call_event_handler("on_assistant_turn_stopped", AssistantTurnStoppedMessage{aggregation, interrupted, ts});
  if (!aggregation.empty()) {
    co_await broadcast_frame([&]() -> FramePtr {
      auto f = std::make_shared<LLMContextAssistantTurnFrame>();
      f->text = aggregation;
      f->timestamp = ts;
      return f;
    });
  }
  assistant_turn_start_timestamp_.clear();
}

Awaitable<void> LLMAssistantAggregator::handle_function_call_in_progress(const FunctionCallInProgressFrame& frame) {
  logger::debug("{} FunctionCallInProgressFrame: [{}:{}]", name(), frame.function_name, frame.tool_call_id);
  context_->add_message(
      {{"role", "assistant"},
       {"tool_calls", json::array{json::object{{"id", frame.tool_call_id},
                                               {"function", json::object{{"name", frame.function_name},
                                                                         {"arguments", json::serialize(frame.arguments)}}},
                                               {"type", "function"}}}}});
  if (frame.cancel_on_interruption) {
    context_->add_message({{"role", "tool"}, {"content", "IN_PROGRESS"}, {"tool_call_id", frame.tool_call_id}});
  } else {
    // An async call: the LLM is told it started and gets the result later.
    context_->add_message(async_tool_messages::build_started_message(frame.tool_call_id));
  }
  auto copy = std::make_shared<FunctionCallInProgressFrame>(frame);
  function_calls_in_progress_[frame.tool_call_id] = copy;
  co_return;
}

void LLMAssistantAggregator::update_function_call_result(const std::string& tool_call_id, const std::string& result) {
  for (auto& m : context_->mutable_messages()) {
    if (!m.is_object()) continue;
    auto& o = m.as_object();
    auto* role = o.if_contains("role");
    auto* id = o.if_contains("tool_call_id");
    if (role && role->is_string() && role->as_string() == "tool" && id && id->is_string() && id->as_string() == tool_call_id)
      o["content"] = result;
  }
}

Awaitable<void> LLMAssistantAggregator::handle_function_call_result(const FunctionCallResultFrame& frame) {
  logger::debug("{} FunctionCallResultFrame: [{}:{}]", name(), frame.function_name, frame.tool_call_id);
  auto it = function_calls_in_progress_.find(frame.tool_call_id);
  if (it == function_calls_in_progress_.end() || !it->second) {
    logger::warning("FunctionCallResultFrame tool_call_id [{}] is not running", frame.tool_call_id);
    co_return;
  }
  auto in_progress = it->second;
  auto group_id = in_progress->group_id;
  bool is_final = frame.properties ? frame.properties->is_final : true;
  std::string result = frame.result.is_null() ? "COMPLETED" : json::serialize(frame.result);

  if (is_final) {
    bool deferred = is_deferred(*in_progress);
    function_calls_in_progress_.erase(it);
    if (deferred) {
      // The conversation moved on while the call ran: the model hears of the result in a developer message,
      // not in the tool message it has already seen.
      context_->add_message(async_tool_messages::build_final_result_message(frame.tool_call_id, result));
    } else {
      update_function_call_result(frame.tool_call_id, result);
    }
  } else if (frame.result.is_null()) {
    logger::warning("{} result_callback called with is_final=false but no result!", name());
  } else {
    context_->add_message(async_tool_messages::build_intermediate_result_message(frame.tool_call_id, result));
  }

  bool run_llm = false;
  // An image that answered this call's image request goes in after the result, and runs the LLM.
  if (auto image = function_calls_image_results_.find(frame.tool_call_id);
      image != function_calls_image_results_.end()) {
    auto held = std::move(image->second);
    function_calls_image_results_.erase(image);
    run_llm = co_await maybe_append_image_to_context(*held);
  }
  if (!frame.result.is_null()) {
    if (frame.properties && frame.properties->run_llm) {
      run_llm = *frame.properties->run_llm;
    } else if (frame.run_llm) {
      run_llm = *frame.run_llm;
    } else if (group_id) {
      // Run once the whole parallel batch has its results.
      run_llm = true;
      for (auto& [id, f] : function_calls_in_progress_)
        if (f && f->group_id == group_id && id != frame.tool_call_id) run_llm = false;
    } else {
      run_llm = true;
    }
  }
  if (run_llm) context_push_owed_ = true;
  if (context_push_owed_ && !user_speaking_) co_await maybe_push_context();

  if (frame.properties && frame.properties->on_context_updated) {
    context_updated_tasks_.push_back(create_task(frame.properties->on_context_updated(), "on_context_updated"));
  }
}

Awaitable<void> LLMAssistantAggregator::handle_user_image_frame(std::shared_ptr<UserImageRawFrame> frame) {
  bool appended = false;
  auto& request = frame->request;
  if (request && request->tool_call_id && function_calls_in_progress_.contains(*request->tool_call_id)) {
    // The image answers a function call: hold it until the call's result is in the context, and
    // let the call finish now that its image is here.
    function_calls_image_results_[*request->tool_call_id] = frame;
    if (request->result_callback) co_await request->result_callback(json::value(nullptr), std::nullopt);
  } else {
    appended = co_await maybe_append_image_to_context(*frame);
  }
  if (appended && frame->run_llm.value_or(true)) co_await push_context_frame(FrameDirection::Upstream);
}

Awaitable<void> LLMAssistantAggregator::handle_user_file_frame(const UserFileRawFrame& frame) {
  if (!frame.append_to_context.value_or(false)) co_return;
  context_->add_message(LLMContext::create_file_message(frame.type, frame.format, frame.file, frame.filename,
                                                        frame.text));
  if (frame.run_llm.value_or(true)) co_await push_context_frame(FrameDirection::Upstream);
}

Awaitable<bool> LLMAssistantAggregator::maybe_append_image_to_context(const UserImageRawFrame& frame) {
  if (!frame.append_to_context.value_or(false)) co_return false;
  EncodedImage encoded;
  std::exception_ptr failure;
  try {
    encoded = co_await to_thread([image = frame.image, size = frame.size, format = frame.format] {
      return encode_image(image, size, format);
    });
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure) {
    co_await push_error("Could not encode a user image for the LLM context", failure);
    co_return false;
  }
  context_->add_message(LLMContext::create_image_message(encoded.data, encoded.mime_type, frame.text));
  co_return true;
}

Awaitable<void> LLMAssistantAggregator::maybe_push_context() {
  if (has_queued_frame(frame_type<FunctionCallResultFrame>()) || has_queued_frame(frame_type<LLMMessagesAppendFrame>())) {
    logger::debug("{}: More results or appends queued - deferring context frame push.", name());
  } else if (bot_speaking_) {
    logger::debug("{}: Bot is speaking - deferring context frame push.", name());
    push_context_on_bot_stopped_speaking_ = true;
  } else {
    logger::debug("{}: Pushing context frame!", name());
    push_context_on_bot_stopped_speaking_ = false;
    context_push_owed_ = false;
    co_await push_context_frame(FrameDirection::Upstream);
  }
}

bool LLMAssistantAggregator::is_deferred(const FunctionCallInProgressFrame& in_progress) const {
  if (in_progress.cancel_on_interruption) return false;
  auto field = [](const json::object& o, const char* key) -> std::string_view {
    auto* v = o.if_contains(key);
    return v && v->is_string() ? std::string_view(v->as_string()) : std::string_view();
  };
  bool after_placeholder = false;
  for (auto& message : context_->messages()) {
    if (!message.is_object() || is_llm_specific_message(message.as_object())) continue;
    auto& m = message.as_object();
    auto role = field(m, "role");
    if (!after_placeholder) {
      after_placeholder = role == "tool" && field(m, "tool_call_id") == in_progress.tool_call_id;
      continue;
    }
    // A sibling's placeholder or result, or assistant output, leaves the call undeferred.
    if (role == "tool" || role == "assistant") continue;
    auto payload = async_tool_messages::parse_message(message);
    if (payload && payload->tool_call_id != in_progress.tool_call_id) continue;  // A sibling's update or result.
    return true;
  }
  return !after_placeholder;
}

Awaitable<void> LLMAssistantAggregator::handle_function_call_cancel(const FunctionCallCancelFrame& frame) {
  logger::debug("{} FunctionCallCancelFrame: [{}:{}]", name(), frame.function_name, frame.tool_call_id);
  function_calls_image_results_.erase(frame.tool_call_id);
  auto it = function_calls_in_progress_.find(frame.tool_call_id);
  if (it == function_calls_in_progress_.end() || !it->second) co_return;
  auto call = it->second;
  if (call->cancel_on_interruption) {
    update_function_call_result(frame.tool_call_id, "CANCELLED");
  } else {
    // Settled through the channel results use, whether or not the conversation moved on: the notice says the
    // call did not complete.
    context_->add_message(async_tool_messages::build_cancelled_message(frame.tool_call_id));
  }
  function_calls_in_progress_.erase(it);
  if (!frame.run_llm || user_speaking_) co_return;
  if (call->group_id) {
    for (auto& [_, f] : function_calls_in_progress_)
      if (f && f->group_id == call->group_id) co_return;
  }
  co_await maybe_push_context();
}

LLMContextAggregatorPair::LLMContextAggregatorPair(LLMContextPtr context, LLMUserAggregatorParams user_params,
                                                   LLMAssistantAggregatorParams assistant_params)
    : user_(std::make_shared<LLMUserAggregator>(context, std::move(user_params))),
      assistant_(std::make_shared<LLMAssistantAggregator>(context, std::move(assistant_params))) {}

}  // namespace pipecat
