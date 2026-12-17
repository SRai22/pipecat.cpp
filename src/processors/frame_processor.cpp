#include "pipecat/processors/frame_processor.hpp"

#include <stdexcept>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

//
// Queues
//

size_t FrameProcessor::InputQueue::put(QueueItem item) {
  auto& q = is<StartFrame>(item.frame) ? start_ : is<SystemFrame>(item.frame) ? system_ : other_;
  size_t dropped = 0;
  if (keep_latest_ && !item.callback && keep_latest_(item.frame)) {
    dropped = std::erase_if(q, [&](const QueueItem& old) {
      return old.direction == item.direction && !old.callback && keep_latest_(old.frame);
    });
  }
  q.push_back(std::move(item));
  cond_.notify_one();
  return dropped;
}

Awaitable<FrameProcessor::QueueItem> FrameProcessor::InputQueue::get() {
  while (start_.empty() && system_.empty() && other_.empty()) co_await cond_.wait();
  auto& q = !start_.empty() ? start_ : !system_.empty() ? system_ : other_;
  QueueItem item = std::move(q.front());
  q.pop_front();
  co_return item;
}

void FrameProcessor::ProcessQueue::put(QueueItem item) {
  items_.push_back(std::move(item));
  cond_.notify_one();
}

Awaitable<FrameProcessor::QueueItem> FrameProcessor::ProcessQueue::get() {
  while (items_.empty()) co_await cond_.wait();
  QueueItem item = std::move(items_.front());
  items_.pop_front();
  co_return item;
}

void FrameProcessor::ProcessQueue::reset() {
  std::erase_if(items_, [](const QueueItem& i) { return i.frame->interruptible; });
}

bool FrameProcessor::ProcessQueue::has_frame(const FrameTypeTest& test) const {
  for (const auto& i : items_)
    if (test(i.frame)) return true;
  return false;
}

FrameTypeTest droppable_video() {
  return [](const FramePtr& frame) {
    if (!is<InputImageRawFrame>(frame)) return false;
    auto* user = frame_cast<UserImageRawFrame>(frame);
    return !(user && user->request);
  };
}

//
// FrameProcessor
//

FrameProcessor::FrameProcessor(Options options, const char* type_name)
    : BaseObject(options.name ? *options.name : default_object_name(type_name)),
      enable_direct_mode_(options.enable_direct_mode),
      metrics_(options.metrics ? std::move(options.metrics) : std::make_unique<FrameProcessorMetrics>()),
      input_queue_(std::move(options.keep_latest)) {
  metrics_->set_processor_name(name());
  setup_done_.set();
  register_event_handler("on_before_process_frame", true);
  register_event_handler("on_after_process_frame", true);
  register_event_handler("on_before_push_frame", true);
  register_event_handler("on_after_push_frame", true);
  register_event_handler("on_error", true);
  register_event_handler("on_usable_changed");
}

FrameProcessor::~FrameProcessor() = default;

Awaitable<void> FrameProcessor::set_usable(bool is_usable) {
  if (is_usable == is_usable_) co_return;
  is_usable_ = is_usable;
  logger::debug("{}: {}", name(), is_usable ? "usable" : "no longer usable");
  co_await call_event_handler("on_usable_changed", is_usable);
}

const FrameProcessorSetup& FrameProcessor::processor_setup() const {
  if (!setup_) throw std::runtime_error(name() + " is still not set up.");
  return *setup_;
}

PipelineWorker& FrameProcessor::pipeline_worker() const {
  auto* w = processor_setup().pipeline_worker;
  if (!w) throw std::runtime_error(name() + ": no pipeline worker");
  return *w;
}

BaseClock& FrameProcessor::get_clock() const { return *processor_setup().clock; }

Awaitable<void> FrameProcessor::start_ttfb_metrics(std::optional<double> start_time) {
  if (can_generate_metrics() && metrics_enabled())
    metrics_->start_ttfb_metrics(start_time, report_only_initial_ttfb());
  co_return;
}

Awaitable<void> FrameProcessor::cancel_ttfb_metrics() {
  if (can_generate_metrics() && metrics_enabled()) metrics_->cancel_ttfb_metrics();
  co_return;
}

Awaitable<void> FrameProcessor::stop_ttfb_metrics(std::optional<double> end_time) {
  if (can_generate_metrics() && metrics_enabled())
    if (auto f = metrics_->stop_ttfb_metrics(end_time)) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::stop_ttfat_metrics(std::optional<double> end_time) {
  if (can_generate_metrics() && metrics_enabled())
    if (auto f = metrics_->stop_ttfat_metrics(end_time)) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::process_ttfa_metrics(const AudioRawFrame& frame) {
  if (can_generate_metrics() && metrics_enabled())
    if (auto f = metrics_->process_ttfa_metrics(frame.audio, frame.sample_rate, frame.num_channels))
      co_await push_frame(f);
}

Awaitable<void> FrameProcessor::start_processing_metrics(std::optional<double> start_time) {
  if (can_generate_metrics() && metrics_enabled()) metrics_->start_processing_metrics(start_time);
  co_return;
}

Awaitable<void> FrameProcessor::stop_processing_metrics(std::optional<double> end_time) {
  if (can_generate_metrics() && metrics_enabled())
    if (auto f = metrics_->stop_processing_metrics(end_time)) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::start_llm_usage_metrics(const LLMTokenUsage& tokens) {
  if (can_generate_metrics() && usage_metrics_enabled())
    if (auto f = metrics_->start_llm_usage_metrics(tokens)) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::start_stt_usage_metrics(const STTUsage& usage) {
  if (can_generate_metrics() && usage_metrics_enabled())
    if (auto f = metrics_->start_stt_usage_metrics(usage)) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::start_tts_usage_metrics(const std::string& text) {
  if (can_generate_metrics() && usage_metrics_enabled())
    if (auto f = metrics_->start_tts_usage_metrics(text)) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::start_text_aggregation_metrics() {
  if (can_generate_metrics() && metrics_enabled()) metrics_->start_text_aggregation_metrics();
  co_return;
}

Awaitable<void> FrameProcessor::stop_text_aggregation_metrics() {
  if (can_generate_metrics() && metrics_enabled())
    if (auto f = metrics_->stop_text_aggregation_metrics()) co_await push_frame(f);
}

Awaitable<void> FrameProcessor::stop_all_metrics() {
  co_await stop_ttfb_metrics();
  co_await stop_processing_metrics();
  co_await stop_text_aggregation_metrics();
}

Awaitable<void> FrameProcessor::setup(const FrameProcessorSetup& setup) {
  co_await BaseObject::setup(*setup.task_manager);
  setup_ = setup;
}

void FrameProcessor::setup_started() { setup_done_.clear(); }

void FrameProcessor::setup_finished() {
  setup_done_.set();
  maybe_create_input_task();
}

Awaitable<void> FrameProcessor::cleanup() {
  co_await BaseObject::cleanup();
  co_await cancel_pause_watcher();
  co_await cancel_input_task();
  co_await cancel_process_task();
}

void FrameProcessor::link(FrameProcessor* processor) {
  next_ = processor;
  processor->prev_ = this;
  logger::debug("Linking {} -> {}", name(), processor->name());
}

Awaitable<void> FrameProcessor::queue_frame(FramePtr frame, FrameDirection direction, FrameCallback callback) {
  if (cancelling_) co_return;

  if (enable_direct_mode_) {
    if (is<StartFrame>(frame)) co_await setup_done_.wait();
    co_await process_one(std::move(frame), direction, std::move(callback));
    co_return;
  }

  bool is_start = is<StartFrame>(frame);
  if (auto dropped = input_queue_.put({std::move(frame), direction, std::move(callback)})) {
    if (dropped_frames_.fetch_add(dropped) == 0)
      logger::warning("{}: slower than its input, replacing queued frames with newer ones", name());
  }

  // Nothing drains the queue until the StartFrame is here and this processor
  // is set up; frames pushed earlier wait, and the StartFrame jumps ahead.
  if (is_start) {
    start_received_ = true;
    maybe_create_input_task();
  }
}

Awaitable<void> FrameProcessor::pause_processing_frames() {
  should_block_frames_ = true;
  if (process_event_) process_event_->clear();
  co_return;
}

Awaitable<void> FrameProcessor::pause_processing_system_frames() {
  should_block_system_frames_ = true;
  if (input_event_) input_event_->clear();
  co_return;
}

Awaitable<void> FrameProcessor::resume_processing_frames() {
  if (process_event_) process_event_->set();
  co_return;
}

Awaitable<void> FrameProcessor::resume_processing_system_frames() {
  if (input_event_) input_event_->set();
  co_return;
}

Awaitable<void> FrameProcessor::pause_processing_all_frames_until(std::function<Awaitable<void>()> ready,
                                                                  double timeout) {
  if (enable_direct_mode_) {
    logger::warning("{}: cannot hold frames, this processor runs in direct mode", name());
    co_return;
  }
  co_await cancel_pause_watcher();
  co_await pause_processing_system_frames();
  co_await pause_processing_frames();
  pause_watcher_task_ = create_task(pause_watcher_handler(std::move(ready), timeout), "pause_watcher");
}

Awaitable<void> FrameProcessor::pause_watcher_handler(std::function<Awaitable<void>()> ready, double timeout) {
  try {
    co_await wait_for(ready(), Seconds(timeout));
  } catch (const TimeoutError&) {
    logger::warning("{}: still not ready after {}s, resuming frame processing anyway", name(), timeout);
  }
  co_await resume_processing_system_frames();
  co_await resume_processing_frames();
}

Awaitable<void> FrameProcessor::cancel_pause_watcher() {
  if (!pause_watcher_task_) co_return;
  auto task = std::move(pause_watcher_task_);
  pause_watcher_task_ = nullptr;
  co_await cancel_task(task);
  co_await resume_processing_system_frames();
  co_await resume_processing_frames();
}

Awaitable<void> FrameProcessor::process_frame(FramePtr frame, FrameDirection direction) {
  if (setup_ && setup_->observer) {
    co_await setup_->observer->on_process_frame(FrameProcessed{this, frame, direction, get_clock().get_time()});
  }

  if (is<StartFrame>(frame)) {
    create_process_task();
  } else if (is<InterruptionFrame>(frame)) {
    co_await start_interruption();
    co_await stop_all_metrics();
  } else if (is<CancelFrame>(frame)) {
    cancelling_ = true;
    co_await cancel_process_task();
  } else if (auto* p = frame_cast<FrameProcessorPauseFrame>(frame)) {
    if (p->processor && p->processor.name() == name()) co_await pause_processing_frames();
  } else if (auto* pu = frame_cast<FrameProcessorPauseUrgentFrame>(frame)) {
    if (pu->processor && pu->processor.name() == name()) co_await pause_processing_frames();
  } else if (auto* r = frame_cast<FrameProcessorResumeFrame>(frame)) {
    if (r->processor && r->processor.name() == name()) co_await resume_processing_frames();
  } else if (auto* ru = frame_cast<FrameProcessorResumeUrgentFrame>(frame)) {
    if (ru->processor && ru->processor.name() == name()) co_await resume_processing_frames();
  }
}

Awaitable<void> FrameProcessor::push_error(const std::string& error_msg, std::exception_ptr exception, bool fatal,
                                           std::optional<ErrorCategory> category, bool force_treat_as_permanent) {
  auto error = std::make_shared<ErrorFrame>(error_msg);
  error->exception = exception;
  error->processor = this;
  error->category = category;
  error->fatal = fatal;
  co_await push_error_frame(error, force_treat_as_permanent);
}

Awaitable<void> FrameProcessor::push_error_frame(std::shared_ptr<ErrorFrame> error, bool force_treat_as_permanent) {
  if (!error->processor) error->processor = this;
  if (!error->category && error->exception) {
    error->category = classify_error(error->exception);
    if (!error->category) error->category = classify_http_exception(error->exception);
  }
  if (!error->category) error->category = ErrorCategory::Unknown;

  // Before anything sees the error, so handlers read the verdict that came with it.
  if (force_treat_as_permanent || is_permanent(*error->category)) co_await set_usable(false);

  co_await call_event_handler("on_error", error);
  logger::error("{} error: {}", error->processor.name(), error->error);
  co_await push_frame(error, FrameDirection::Upstream);
}

Awaitable<void> FrameProcessor::push_frame(FramePtr frame, FrameDirection direction) {
  co_await call_event_handler("on_before_push_frame", frame);
  co_await internal_push_frame(frame, direction);
  co_await call_event_handler("on_after_push_frame", frame);
}

Awaitable<void> FrameProcessor::broadcast_interruption() {
  logger::debug("{}: broadcasting interruption", name());
  reset_process_task();
  co_await stop_all_metrics();
  co_await broadcast_frame<InterruptionFrame>();
}

Awaitable<void> FrameProcessor::broadcast_frame(const std::function<FramePtr()>& make) {
  auto down = make();
  auto up = make();
  down->broadcast_sibling_id = up->id;
  up->broadcast_sibling_id = down->id;
  co_await push_frame(down, FrameDirection::Downstream);
  co_await push_frame(up, FrameDirection::Upstream);
}

Awaitable<void> FrameProcessor::broadcast_frame_instance(const FramePtr& frame) {
  co_await broadcast_frame([&frame]() {
    auto copy = frame->clone();
    copy->renew_identity();
    return copy;
  });
}

bool FrameProcessor::has_queued_frame(const FrameTypeTest& test) const { return process_queue_.has_frame(test); }

Awaitable<void> FrameProcessor::start_interruption() {
  std::exception_ptr error;
  try {
    bool current_uninterruptible = process_current_frame_ && !process_current_frame_->interruptible;
    if (current_uninterruptible) {
      // Never cancel an uninterruptible frame in progress; only flush the queue.
      process_queue_.reset();
    } else {
      // Recreating the process task resets the queue, keeping uninterruptible frames.
      co_await cancel_process_task();
      create_process_task();
    }
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await push_error("Uncaught exception handling start_interruption: " + exception_message(error), error,
                        false, ErrorCategory::Unknown);
  }
}

Awaitable<bool> FrameProcessor::cancel_frame_in_progress(const FramePtr& frame) {
  if (process_current_frame_ != frame || !process_frame_task_) co_return false;
  co_await cancel_process_task();
  process_frame_task_ = create_task(process_frame_task_handler(), "process_frame_task");
  co_return true;
}

Awaitable<void> FrameProcessor::internal_push_frame(FramePtr frame, FrameDirection direction) {
  std::exception_ptr error;
  try {
    BaseObserver* observer = setup_ ? setup_->observer : nullptr;
    int64_t timestamp = setup_ ? get_clock().get_time() : 0;
    FrameProcessor* dest = direction == FrameDirection::Downstream ? next_ : prev_;
    if (dest) {
      logger::trace("Pushing {} from {} to {}", frame->name(), name(), dest->name());
      if (observer) co_await observer->on_push_frame(FramePushed{this, dest, frame, direction, timestamp});
      co_await dest->queue_frame(frame, direction);
    }
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await push_error("Uncaught exception: " + exception_message(error), error, false, ErrorCategory::Unknown);
  }
}

void FrameProcessor::maybe_create_input_task() {
  if (!start_received_ || !setup_done_.is_set()) return;
  if (!has_task_manager()) {
    logger::error("{}: can't start, setup ended before FrameProcessor::setup() was called", name());
    return;
  }
  create_input_task();
}

void FrameProcessor::create_input_task() {
  if (enable_direct_mode_ || input_frame_task_) return;
  input_event_ = std::make_shared<Event>();
  input_frame_task_ = create_task(input_frame_task_handler(), "input_frame_task");
}

Awaitable<void> FrameProcessor::cancel_input_task() {
  if (input_frame_task_) {
    auto task = std::move(input_frame_task_);
    input_frame_task_ = nullptr;
    co_await cancel_task(task, Seconds(INPUT_TASK_CANCEL_TIMEOUT_SECS));
  }
}

void FrameProcessor::create_process_task() {
  if (enable_direct_mode_ || process_frame_task_) return;
  reset_process_task();
  process_frame_task_ = create_task(process_frame_task_handler(), "process_frame_task");
}

void FrameProcessor::reset_process_task() {
  if (enable_direct_mode_) return;
  should_block_frames_ = false;
  process_event_ = std::make_shared<Event>();
  process_queue_.reset();
}

Awaitable<void> FrameProcessor::cancel_process_task() {
  if (process_frame_task_) {
    auto task = std::move(process_frame_task_);
    process_frame_task_ = nullptr;
    co_await cancel_task(task);
  }
}

Awaitable<void> FrameProcessor::process_one(FramePtr frame, FrameDirection direction, FrameCallback callback) {
  std::exception_ptr error;
  try {
    co_await call_event_handler("on_before_process_frame", frame);
    co_await process_frame(frame, direction);
    if (callback) co_await callback(*this, frame, direction);
    co_await call_event_handler("on_after_process_frame", frame);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await push_error("Error processing frame: " + exception_message(error), error, false,
                        ErrorCategory::Unknown);
  }
}

Awaitable<void> FrameProcessor::input_frame_task_handler() {
  while (true) {
    auto item = co_await input_queue_.get();

    if (should_block_system_frames_ && input_event_) {
      auto ev = input_event_;
      co_await ev->wait();
      ev->clear();
      should_block_system_frames_ = false;
    }

    if (is<SystemFrame>(item.frame)) {
      co_await process_one(std::move(item.frame), item.direction, std::move(item.callback));
    } else {
      process_queue_.put(std::move(item));
    }
  }
}

Awaitable<void> FrameProcessor::process_frame_task_handler() {
  while (true) {
    process_current_frame_ = nullptr;
    auto item = co_await process_queue_.get();
    process_current_frame_ = item.frame;

    if (should_block_frames_ && process_event_) {
      auto ev = process_event_;
      co_await ev->wait();
      ev->clear();
      should_block_frames_ = false;
    }

    co_await process_one(std::move(item.frame), item.direction, std::move(item.callback));
  }
}

}  // namespace pipecat
