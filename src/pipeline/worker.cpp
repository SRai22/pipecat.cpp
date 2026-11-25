#include "pipecat/pipeline/worker.hpp"

#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/transports/base_input.hpp"
#include "pipecat/transports/base_output.hpp"

#include <chrono>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

constexpr double FLUSH_PROGRESS_PERIOD_SECS = 1.0;

/// Sets `idle_event` whenever a frame that counts as activity is pushed.
class IdleFrameObserver : public BaseObserver {
 public:
  IdleFrameObserver(Event& idle_event, std::vector<FrameTypeTest> types)
      : BaseObserver(default_object_name("IdleFrameObserver"), false),
        idle_event_(idle_event),
        types_(std::move(types)) {}

  Awaitable<void> on_push_frame(const FramePushed& data) override {
    if (matches_any(data.frame, types_)) idle_event_.set();
    co_return;
  }

 private:
  Event& idle_event_;
  std::vector<FrameTypeTest> types_;
};

}  // namespace

namespace {

/// Adds what the transports at or inside `processor` do to `out`; one that does it makes the key true.
void add_capabilities(const FrameProcessor& processor, boost::json::object& out) {
  auto add = [&](const char* key, bool value) {
    auto* v = out.if_contains(key);
    out[key] = value || (v && v->as_bool());
  };
  if (auto* input = dynamic_cast<const BaseInputTransport*>(&processor)) {
    add("audio_in", input->params().audio_in_enabled);
    add("video_in", input->params().video_in_enabled);
    // With video in, the application picks the sources, so a screen share is unknown.
    if (!input->params().video_in_enabled) add("screen_in", false);
  }
  if (auto* output = dynamic_cast<const BaseOutputTransport*>(&processor)) {
    add("audio_out", output->params().audio_out_enabled);
    add("video_out", output->params().video_out_enabled);
  }
  for (auto& child : processor.processors()) add_capabilities(*child, out);
}

}  // namespace

boost::json::object PipelineWorker::capabilities() const {
  boost::json::object out;
  out["metrics"] = options_.params.enable_metrics;
  add_capabilities(*pipeline_, out);
  return out;
}

PipelineWorker::PipelineWorker(FrameProcessorPtr pipeline, PipelineWorkerOptions options)
    : BaseWorker(options.name, options.active, "PipelineWorker"),
      options_(std::move(options)),
      user_pipeline_(std::move(pipeline)) {
  clock_ = options_.clock ? std::move(options_.clock) : std::make_unique<SystemClock>();

  auto observers = options_.observers;
  if (options_.idle_timeout_frames.empty()) {
    options_.idle_timeout_frames = {frame_type<BotSpeakingFrame>(), frame_type<InterimTranscriptionFrame>(),
                                    frame_type<TranscriptionFrame>(), frame_type<UserSpeakingFrame>(),
                                    frame_type<UserStartedSpeakingFrame>()};
  }
  if (options_.idle_timeout_secs) {
    observers.push_back(std::make_shared<IdleFrameObserver>(idle_event_, options_.idle_timeout_frames));
  }
  if (options_.enable_rtvi) {
    auto rtvi = std::make_shared<RTVIProcessor>();
    observers.push_back(rtvi->create_rtvi_observer(options_.rtvi_observer_params.value_or(RTVIObserverParams{})));
    rtvi->add_event_handler("on_client_ready", [r = rtvi.get()]() -> Awaitable<void> { co_await r->set_bot_ready(); });
    rtvi_ = rtvi;
  }

  auto push_up = [this](FramePtr f, FrameDirection d) { return source_push_frame(std::move(f), d); };
  auto push_down = [this](FramePtr f, FrameDirection d) { return sink_push_frame(std::move(f), d); };
  source_ = std::make_shared<PipelineSource>(push_up, name() + "::Source");
  sink_ = std::make_shared<PipelineSink>(push_down, name() + "::Sink");
  std::vector<FrameProcessorPtr> processors;
  if (rtvi_) processors.push_back(rtvi_);
  processors.push_back(user_pipeline_);
  pipeline_ = std::make_shared<Pipeline>(processors, source_, sink_);
  observer_ = std::make_shared<WorkerObserver>(observers);

  register_event_handler("on_frame_reached_upstream");
  register_event_handler("on_frame_reached_downstream");
  register_event_handler("on_heartbeat_timeout");
  register_event_handler("on_idle_timeout");
  register_event_handler("on_pipeline_flushed");
  register_event_handler("on_pipeline_started");
  register_event_handler("on_pipeline_finished");
  register_event_handler("on_pipeline_timeout");
  register_event_handler("on_setup_timeout");
  register_event_handler("on_pipeline_error");

  // Bridge the pipeline lifecycle to the worker lifecycle, so the registry
  // sees this worker as ready and finished.
  add_event_handler("on_pipeline_started", [this](FramePtr) -> Awaitable<void> { co_await start(); });
  add_event_handler("on_pipeline_finished", [this](FramePtr) -> Awaitable<void> { co_await stop(); });
}

PipelineWorker::~PipelineWorker() = default;

void PipelineWorker::add_reached_upstream_filter(std::vector<FrameTypeTest> types) {
  reached_upstream_.insert(reached_upstream_.end(), types.begin(), types.end());
}

void PipelineWorker::add_reached_downstream_filter(std::vector<FrameTypeTest> types) {
  reached_downstream_.insert(reached_downstream_.end(), types.begin(), types.end());
}

Awaitable<void> PipelineWorker::stop_when_done() {
  logger::debug("Task {} scheduled to stop when done", name());
  co_await queue_frame(std::make_shared<EndFrame>());
}

Awaitable<void> PipelineWorker::end(std::optional<std::string> reason) {
  co_await drain_pipeline();
  co_await BaseWorker::end(reason);
}

Awaitable<void> PipelineWorker::activate_worker(const std::string& worker_name, std::optional<boost::json::object> args,
                                                bool deactivate_self) {
  if (deactivate_self) co_await drain_pipeline();
  co_await BaseWorker::activate_worker(worker_name, std::move(args), deactivate_self);
}

Awaitable<void> PipelineWorker::drain_pipeline() {
  if (!process_push_task_ || has_finished()) co_return;
  if (!co_await flush_pipeline())
    logger::warning("{}: proceeding without draining; whatever is still in flight will be cut off", name());
}

Awaitable<void> PipelineWorker::cancel(std::optional<std::string> reason) {
  if (!finished_) co_await internal_cancel(reason);
}

Awaitable<void> PipelineWorker::run(WorkerParams params) {
  if (has_finished()) co_return;

  std::exception_ptr error;
  try {
    if (!co_await setup_within_timeout(params)) {
      co_await internal_cleanup(true);
    } else {
      process_push_task_ = create_task(process_push_queue(), "process_push_queue");
      setup_watch_task_ = create_task(watch_pipeline_setup(), "watch_pipeline_setup");
      co_await finished_event_.wait();
      if (process_push_task_) co_await wait_task(process_push_task_);
    }
  } catch (...) {
    error = std::current_exception();
  }

  if (error && is_cancellation(error)) {
    logger::debug("Pipeline worker {} got cancelled from outside...", name());
    co_await asio::this_coro::reset_cancellation_state();
    if (process_push_task_) {
      co_await internal_cancel();
      co_await finished_event_.wait();
      co_await wait_task(process_push_task_);
    } else {
      // Cancelled while setting up: nothing would consume a CancelFrame.
      co_await cancel_tasks();
      co_await internal_cleanup(true);
    }
  }

  logger::debug("Pipeline worker {} is finishing...", name());
  co_await cancel_tasks();
  co_await cancel_children();
  finished_ = true;
  logger::debug("Pipeline worker {} has finished", name());
  if (error && !is_cancellation(error)) std::rethrow_exception(error);
}

Awaitable<void> PipelineWorker::queue_frame(FramePtr frame, FrameDirection direction) {
  if (direction == FrameDirection::Downstream) {
    push_queue_.put_nowait(std::move(frame));
  } else {
    co_await sink_->queue_frame(std::move(frame), direction);
  }
}

Awaitable<void> PipelineWorker::queue_frames(std::vector<FramePtr> frames, FrameDirection direction) {
  for (auto& f : frames) co_await queue_frame(f, direction);
}

Awaitable<bool> PipelineWorker::flush_pipeline(double timeout, std::shared_ptr<PipelineFlushFrame> probe) {
  auto event = std::make_shared<Event>();
  if (!probe) probe = std::make_shared<PipelineFlushFrame>();
  probe->event = event;
  probe->origin = name();
  logger::debug("{}: pushing flush probe downstream", name());
  flush_progress_[probe->flush_id] = 0;
  auto flush_id = probe->flush_id;
  push_queue_.put_nowait(probe);
  bool result = false;
  while (true) {
    auto frames = frames_reaching_sink_;
    auto reports = flush_progress_[flush_id];
    try {
      co_await wait_for(event->wait(), Seconds(timeout));
      result = true;
      break;
    } catch (const TimeoutError&) {
    }
    bool reported = flush_progress_[flush_id] != reports;
    if (frames_reaching_sink_ == frames && !reported) {
      logger::warning("{}: pipeline flush gave up after {}s of no progress", name(), timeout);
      break;
    }
  }
  flush_progress_.erase(flush_id);
  co_return result;
}

Awaitable<void> PipelineWorker::on_bus_message(BusMessagePtr message) {
  co_await BaseWorker::on_bus_message(message);
  if (message->target && *message->target != name()) co_return;
  if (auto* fp = message_cast<BusFlushProgressMessage>(message)) {
    if (flush_progress_.contains(fp->flush_id)) flush_progress_[fp->flush_id]++;
  } else if (auto* tts = message_cast<BusTTSSpeakMessage>(message)) {
    co_await queue_frame(std::make_shared<TTSSpeakFrame>(tts->text, tts->append_to_context));
  }
}

Awaitable<void> PipelineWorker::handle_worker_end(const BusEndWorkerMessage& message) {
  logger::debug("Worker '{}': received end", name());
  co_await propagate_end_to_children(message);
  co_await queue_frame(std::make_shared<EndFrame>(message.reason));
}

Awaitable<void> PipelineWorker::handle_worker_cancel(const BusCancelWorkerMessage& message) {
  logger::debug("Worker '{}': received cancel", name());
  co_await propagate_cancel_to_children(message);
  co_await cancel(message.reason);
}

Awaitable<void> PipelineWorker::internal_cancel(std::optional<std::string> reason) {
  if (cancelled_) co_return;
  logger::debug("Cancelling pipeline worker {}", name());
  cancelled_ = true;
  co_await queue_frame(std::make_shared<CancelFrame>(reason));
  if (!pipeline_set_up_) request_cancel(pipeline_setup_task_);
  request_cancel(pipeline_start_task_);
}

Awaitable<bool> PipelineWorker::setup_within_timeout(WorkerParams params) {
  try {
    co_await wait_for(internal_setup(params), Seconds(options_.setup_timeout_secs));
    co_return true;
  } catch (const TimeoutError&) {
  }
  logger::error("{}: timeout setting the pipeline up (a processor blocked while connecting?), stopping the pipeline.",
                name());
  co_await call_event_handler("on_setup_timeout");
  co_return false;
}

Awaitable<void> PipelineWorker::internal_setup(WorkerParams params) {
  clock_->start();
  co_await BaseObject::setup(*params.task_manager);
  co_await observer_->setup(task_manager());

  FrameProcessorSetup setup;
  setup.clock = clock_.get();
  setup.task_manager = &task_manager();
  setup.observer = observer_.get();
  setup.pipeline_worker = this;
  setup.audio_in_sample_rate = options_.params.audio_in_sample_rate;
  setup.audio_out_sample_rate = options_.params.audio_out_sample_rate;
  setup.enable_metrics = options_.params.enable_metrics;
  setup.enable_usage_metrics = options_.params.enable_usage_metrics;
  setup.report_only_initial_ttfb = options_.params.report_only_initial_ttfb;
  setup.app_resources = options_.app_resources;

  pipeline_->setup_started();
  pipeline_setup_task_ = create_task(run_pipeline_setup(setup), "pipeline_setup");
  pipeline_start_task_ = create_task(start_pipeline(), "pipeline_start");
}

Awaitable<void> PipelineWorker::run_pipeline_setup(FrameProcessorSetup setup) {
  co_await pipeline_->setup(setup);
  // A cancelled setup never gets here, so the StartFrame stays held and the
  // pipeline is only cleaned up.
  pipeline_set_up_ = true;
  pipeline_->setup_finished();
}

Awaitable<void> PipelineWorker::watch_pipeline_setup() {
  if (!pipeline_setup_task_) co_return;
  try {
    co_await wait_for(wait_task(pipeline_setup_task_), Seconds(options_.setup_timeout_secs));
    co_return;
  } catch (const TimeoutError&) {
  }
  logger::error("{}: timeout setting the pipeline up (a processor blocked while connecting?), stopping the pipeline.",
                name());
  co_await call_event_handler("on_setup_timeout");
  co_await cancel_task(pipeline_setup_task_);
  co_await cancel_task(pipeline_start_task_);
}

Awaitable<void> PipelineWorker::start_pipeline() {
  auto frame = std::make_shared<StartFrame>();
  frame->audio_in_sample_rate = options_.params.audio_in_sample_rate;
  frame->audio_out_sample_rate = options_.params.audio_out_sample_rate;
  frame->enable_metrics = options_.params.enable_metrics;
  frame->enable_usage_metrics = options_.params.enable_usage_metrics;
  frame->report_only_initial_ttfb = options_.params.report_only_initial_ttfb;
  frame->metadata = options_.params.start_metadata;
  co_await pipeline_->queue_frame(frame);
  pipeline_started_ok_ = co_await wait_for_pipeline_start(frame);
}

Awaitable<bool> PipelineWorker::wait_for_pipeline_start(FramePtr frame) {
  logger::debug("{}: Starting. Waiting for {} to reach the end of the pipeline...", name(), frame->name());
  if (pipeline_setup_task_) co_await wait_task(pipeline_setup_task_);
  bool timed_out = false;
  try {
    co_await wait_for(pipeline_start_event_.wait(), Seconds(options_.start_timeout_secs));
  } catch (const TimeoutError&) {
    timed_out = true;
  }
  if (timed_out) {
    logger::error("{}: timeout waiting for {} to reach the end of the pipeline (being blocked somewhere?), stopping "
                  "the pipeline.",
                  name(), frame->name());
    co_await call_event_handler("on_pipeline_timeout", frame);
    co_return false;
  }
  pipeline_start_event_.clear();
  logger::debug("{}: {} reached the end of the pipeline, pipeline is now ready.", name(), frame->name());
  co_return true;
}

Awaitable<void> PipelineWorker::wait_for_pipeline_end(FramePtr frame) {
  logger::debug("{}: Closing. Waiting for {} to reach the end of the pipeline...", name(), frame->name());
  if (is<CancelFrame>(frame)) {
    bool timed_out = false;
    try {
      co_await wait_for(pipeline_end_event_.wait(), Seconds(options_.cancel_timeout_secs));
      logger::debug("{}: {} reached the end of the pipeline.", name(), frame->name());
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    if (timed_out) {
      logger::warning("{}: timeout waiting for {} to reach the end of the pipeline (being blocked somewhere?).",
                      name(), frame->name());
      co_await call_event_handler("on_pipeline_timeout", frame);
    }
    co_await call_event_handler("on_pipeline_finished", frame);
  } else {
    co_await pipeline_end_event_.wait();
    logger::debug("{}: {} reached the end of the pipeline, pipeline is closing.", name(), frame->name());
  }
  pipeline_end_event_.clear();
}

Awaitable<void> PipelineWorker::process_push_queue() {
  if (pipeline_start_task_) co_await wait_task(pipeline_start_task_);
  bool running = pipeline_start_task_ && !pipeline_start_task_->cancelled() && pipeline_started_ok_;
  if (running && options_.idle_timeout_secs) idle_monitor_task_ = create_task(idle_monitor_handler(), "idle_monitor");
  if (running && options_.params.enable_metrics && options_.params.send_initial_empty_metrics)
    co_await pipeline_->queue_frame(initial_metrics_frame());

  bool cleanup_pipeline = true;
  while (running) {
    auto frame = co_await push_queue_.get();
    co_await pipeline_->queue_frame(frame);
    bool terminal = is_any<CancelFrame, EndFrame, StopFrame>(frame);
    if (terminal) co_await wait_for_pipeline_end(frame);
    running = !terminal;
    cleanup_pipeline = !is<StopFrame>(frame);
  }
  co_await internal_cleanup(cleanup_pipeline);
  // Nothing finishes the worker if the pipeline never started.
  finished_event_.set();
}

Awaitable<void> PipelineWorker::internal_cleanup(bool cleanup_pipeline) {
  co_await cleanup();
  co_await observer_->cleanup();
  if (cleanup_pipeline) co_await pipeline_->cleanup();
  foreign_probes_.clear();
}

Awaitable<void> PipelineWorker::cancel_children() {
  for (auto& child : children())
    co_await send_bus_message(
        std::make_shared<BusCancelWorkerMessage>(name(), child->name(), name() + " finished"));
}

Awaitable<void> PipelineWorker::cancel_tasks() {
  if (pipeline_setup_task_) co_await cancel_task(pipeline_setup_task_);
  if (pipeline_start_task_) co_await cancel_task(pipeline_start_task_);
  if (setup_watch_task_) co_await cancel_task(std::exchange(setup_watch_task_, nullptr));
  // Called from within the push task when it finishes; never cancel ourselves.
  if (process_push_task_ && !process_push_task_->done) co_await cancel_task(process_push_task_);
  process_push_task_ = nullptr;
  if (heartbeat_push_task_) co_await cancel_task(std::exchange(heartbeat_push_task_, nullptr));
  if (heartbeat_monitor_task_) co_await cancel_task(std::exchange(heartbeat_monitor_task_, nullptr));
  if (idle_monitor_task_) co_await cancel_task(std::exchange(idle_monitor_task_, nullptr));
}

std::shared_ptr<MetricsFrame> PipelineWorker::initial_metrics_frame() {
  std::vector<MetricsDataPtr> data;
  for (auto* p : pipeline_->processors_with_metrics()) {
    auto ttfb = std::make_shared<TTFBMetricsData>();
    ttfb->processor = p->name();
    data.push_back(ttfb);
    auto proc = std::make_shared<ProcessingMetricsData>();
    proc->processor = p->name();
    data.push_back(proc);
  }
  return std::make_shared<MetricsFrame>(data);
}

Awaitable<void> PipelineWorker::source_push_frame(FramePtr frame, FrameDirection direction) {
  if (matches_any(frame, reached_upstream_)) co_await call_event_handler("on_frame_reached_upstream", frame);

  if (auto* f = frame_cast<EndWorkerFrame>(frame)) {
    logger::debug("{}: received end worker frame upstream {}", name(), frame->name());
    co_await queue_frame(std::make_shared<EndFrame>(f->reason));
  } else if (auto* c = frame_cast<CancelWorkerFrame>(frame)) {
    logger::debug("{}: received cancel worker frame upstream {}", name(), frame->name());
    co_await queue_frame(std::make_shared<CancelFrame>(c->reason));
  } else if (is<StopWorkerFrame>(frame)) {
    co_await queue_frame(std::make_shared<StopFrame>());
  } else if (is<InterruptionWorkerFrame>(frame)) {
    co_await pipeline_->queue_frame(std::make_shared<InterruptionFrame>());
  } else if (auto error = frame_ptr_cast<ErrorFrame>(frame)) {
    co_await call_event_handler("on_pipeline_error", error);
    if (error->fatal) {
      logger::error("A fatal error occurred: {}", error->to_string());
      co_await internal_cancel("fatal error: " + error->error);
    } else if (auto processor = error->processor.lock(); processor && !processor->is_usable()) {
      co_await handle_unusable_processor(processor.get());
    } else {
      // An error from a processor that is usable again means it recovered; it may be reported again later.
      if (auto processor = error->processor.lock()) unusable_processors_.erase(processor.get());
      logger::warning("{}: Something went wrong: {}", name(), error->to_string());
    }
  } else if (auto probe = frame_ptr_cast<PipelineFlushFrame>(frame)) {
    co_await advance_flush_probe(probe, false);
  }
}

Awaitable<void> PipelineWorker::handle_unusable_processor(FrameProcessor* processor) {
  if (unusable_processors_.contains(processor)) co_return;
  unusable_processors_.insert(processor);
  logger::error("{}: {} can no longer do its job", name(), processor->name());
  if (options_.processor_unusable_policy == ProcessorUnusablePolicy::End) {
    co_await stop_when_done();
  } else if (options_.processor_unusable_policy == ProcessorUnusablePolicy::Cancel) {
    co_await internal_cancel(processor->name() + " can no longer do its job");
  }
}

Awaitable<void> PipelineWorker::sink_push_frame(FramePtr frame, FrameDirection direction) {
  if (matches_any(frame, reached_downstream_)) co_await call_event_handler("on_frame_reached_downstream", frame);
  if (!is<HeartbeatFrame>(frame)) frames_reaching_sink_++;

  if (is<StartFrame>(frame)) {
    co_await call_event_handler("on_pipeline_started", frame);
    co_await observer_->on_pipeline_started();
    if (options_.params.enable_heartbeats && !heartbeat_push_task_) {
      heartbeat_push_task_ = create_task(heartbeat_push_handler(), "heartbeat_push");
      heartbeat_monitor_task_ = create_task(heartbeat_monitor_handler(), "heartbeat_monitor");
    }
    pipeline_start_event_.set();
  } else if (is<EndFrame>(frame) || is<StopFrame>(frame)) {
    co_await call_event_handler("on_pipeline_finished", frame);
    pipeline_end_event_.set();
  } else if (is<CancelFrame>(frame)) {
    pipeline_end_event_.set();
  } else if (auto hb = frame_ptr_cast<HeartbeatFrame>(frame)) {
    heartbeat_queue_.put_nowait(hb);
  } else if (auto* ew = frame_cast<EndWorkerFrame>(frame)) {
    co_await queue_frame(std::make_shared<EndWorkerFrame>(ew->reason), FrameDirection::Upstream);
  } else if (is<StopWorkerFrame>(frame)) {
    co_await queue_frame(std::make_shared<StopWorkerFrame>(), FrameDirection::Upstream);
  } else if (auto* cw = frame_cast<CancelWorkerFrame>(frame)) {
    co_await queue_frame(std::make_shared<CancelWorkerFrame>(cw->reason), FrameDirection::Upstream);
  } else if (is<InterruptionWorkerFrame>(frame)) {
    co_await queue_frame(std::make_shared<InterruptionWorkerFrame>(), FrameDirection::Upstream);
  } else if (auto probe = frame_ptr_cast<PipelineFlushFrame>(frame)) {
    co_await advance_flush_probe(probe, true);
  }
}

Awaitable<void> PipelineWorker::advance_flush_probe(std::shared_ptr<PipelineFlushFrame> frame, bool at_sink) {
  // The probe goes down to the sink, back up to the source and down again;
  // only the second arrival at the sink settles it, so work a processor starts
  // by pushing upstream (e.g. after a function call result) is waited for too.
  auto next = std::make_shared<PipelineFlushFrame>();
  next->event = frame->event;
  next->origin = frame->origin;
  next->flush_id = frame->flush_id;
  if (!at_sink) {
    next->returning = true;
    co_await source_->push_frame(next, FrameDirection::Downstream);
  } else if (!frame->returning) {
    co_await sink_->push_frame(next, FrameDirection::Upstream);
  } else {
    foreign_probes_.erase(frame->flush_id);
    co_await call_event_handler("on_pipeline_flushed", frame);
    if (frame->event) frame->event->set();
  }
}

Awaitable<void> PipelineWorker::heartbeat_push_handler() {
  while (true) {
    co_await pipeline_->queue_frame(std::make_shared<HeartbeatFrame>(clock_->get_time()));
    co_await sleep(Seconds(options_.params.heartbeats_period_secs));
  }
}

Awaitable<void> PipelineWorker::heartbeat_monitor_handler() {
  double wait_time = options_.params.heartbeats_monitor_secs;
  while (true) {
    bool timed_out = false;
    try {
      auto frame = co_await wait_for(heartbeat_queue_.get(), Seconds(wait_time));
      logger::trace("{}: heartbeat frame processed in {} seconds", name(),
                    (clock_->get_time() - frame->timestamp) / 1e9);
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    if (timed_out) {
      logger::warning("{}: heartbeat frame not received for more than {} seconds", name(), wait_time);
      co_await call_event_handler("on_heartbeat_timeout");
    }
  }
}

Awaitable<void> PipelineWorker::idle_monitor_handler() {
  bool running = true;
  while (running) {
    bool timed_out = false;
    try {
      co_await wait_for(idle_event_.wait(), Seconds(*options_.idle_timeout_secs));
      idle_event_.clear();
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    if (timed_out) running = co_await idle_timeout_detected();
  }
}

Awaitable<bool> PipelineWorker::idle_timeout_detected() {
  if (cancelled_) co_return false;
  logger::warning("Idle timeout detected.");
  co_await call_event_handler("on_idle_timeout");
  if (!options_.cancel_on_idle_timeout) co_return true;
  logger::warning("Idle pipeline detected, cancelling pipeline worker...");
  co_await cancel("idle timeout");
  if (options_.cancel_runner_on_idle_timeout) {
    logger::warning("...and cancelling the runner.");
    co_await BaseWorker::cancel("idle timeout");
  }
  co_return false;
}

}  // namespace pipecat
