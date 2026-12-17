// Base class for all frame processors.
#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/clocks/clocks.hpp"
#include "pipecat/frames/frames.hpp"
#include "pipecat/observers/base_observer.hpp"
#include "pipecat/processors/metrics/frame_processor_metrics.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class PipelineWorker;
class FrameProcessor;
using FrameProcessorPtr = std::shared_ptr<FrameProcessor>;

/// Called once a queued frame has been processed.
using FrameCallback = std::function<Awaitable<void>(FrameProcessor&, const FramePtr&, FrameDirection)>;

/// What a pipeline gives each processor when setting it up.
struct FrameProcessorSetup {
  BaseClock* clock = nullptr;
  TaskManager* task_manager = nullptr;
  BaseObserver* observer = nullptr;
  PipelineWorker* pipeline_worker = nullptr;
  int audio_in_sample_rate = 16000;
  int audio_out_sample_rate = 24000;
  bool enable_metrics = false;
  bool enable_usage_metrics = false;
  bool enable_tracing = false;
  bool report_only_initial_ttfb = false;
  std::shared_ptr<void> app_resources;
};

/// How long a processor holds frames waiting for readiness before resuming.
inline constexpr double PAUSE_UNTIL_READY_TIMEOUT_SECS = 5.0;
/// Timeout for cancelling the input frame processing task.
inline constexpr double INPUT_TASK_CANCEL_TIMEOUT_SECS = 3.0;

struct FrameProcessorOptions {
  std::optional<std::string> name;
  /// Process frames as they are queued, without the input/process tasks.
  bool enable_direct_mode = false;
  std::unique_ptr<FrameProcessorMetrics> metrics;
  /// Frames this test accepts are "latest wins": a new one replaces an older one of the same direction still
  /// waiting in this processor's input queue, so a stage slower than its input skips ahead instead of building a
  /// backlog (and a delay) that never ends. The frame being processed is not touched, and a frame queued with a
  /// callback is never replaced. Not used in direct mode, which has no queue. See `droppable_video()`.
  FrameTypeTest keep_latest;
};

/// For `FrameProcessorOptions::keep_latest`: raw camera frames (`InputImageRawFrame`), except one that answers an
/// image request, whose result callback a vision function call is waiting for.
FrameTypeTest droppable_video();

/// Base class for all frame processors in the pipeline.
///
/// Processors are linked into a chain and pass frames to the next (downstream)
/// or previous (upstream) processor. Each processor has an input queue served
/// by its own task: the StartFrame first, then system frames, which are
/// processed right away on the input task, then data and control frames,
/// which are handed to a second (process) task and processed in order. An
/// InterruptionFrame cancels the process task and drops queued interruptible
/// frames.
///
/// Processors must outlive the frames that reference them and are held by
/// `std::shared_ptr` in pipelines.
///
/// Events:
/// - on_before_process_frame(FramePtr), on_after_process_frame(FramePtr) (sync)
/// - on_before_push_frame(FramePtr), on_after_push_frame(FramePtr) (sync)
/// - on_error(std::shared_ptr<ErrorFrame>) (sync)
/// - on_usable_changed(bool)
class FrameProcessor : public BaseObject, public std::enable_shared_from_this<FrameProcessor> {
 public:
  using Options = FrameProcessorOptions;
  using BaseObject::setup;

  /// `type_name` names the processor ("<type_name>#<n>") when `options.name` is unset.
  explicit FrameProcessor(Options options = {}, const char* type_name = "FrameProcessor");
  ~FrameProcessor() override;

  virtual bool is_usable() const { return is_usable_; }
  virtual Awaitable<void> set_usable(bool is_usable);

  /// Sub-processors of compound processors (pipelines).
  virtual std::vector<FrameProcessorPtr> processors() const { return {}; }
  /// First processors of compound processors.
  virtual std::vector<FrameProcessor*> entry_processors() const { return {}; }

  FrameProcessor* next() const { return next_; }
  FrameProcessor* previous() const { return prev_; }

  const FrameProcessorSetup& processor_setup() const;
  bool is_set_up() const { return setup_.has_value(); }
  bool metrics_enabled() const { return setup_ && setup_->enable_metrics; }
  bool usage_metrics_enabled() const { return setup_ && setup_->enable_usage_metrics; }
  bool report_only_initial_ttfb() const { return setup_ && setup_->report_only_initial_ttfb; }
  PipelineWorker& pipeline_worker() const;

  virtual std::vector<FrameProcessor*> processors_with_metrics() const { return {}; }
  virtual bool can_generate_metrics() const { return false; }
  FrameProcessorMetrics& metrics() { return *metrics_; }
  void set_model_name(std::optional<std::string> model) { metrics_->set_model_name(std::move(model)); }

  Awaitable<void> start_ttfb_metrics(std::optional<double> start_time = std::nullopt);
  Awaitable<void> cancel_ttfb_metrics();
  Awaitable<void> stop_ttfb_metrics(std::optional<double> end_time = std::nullopt);
  /// Time to first answer token: pushes the measurement once, from the first call after TTFB stopped.
  Awaitable<void> stop_ttfat_metrics(std::optional<double> end_time = std::nullopt);
  Awaitable<void> process_ttfa_metrics(const AudioRawFrame& frame);
  Awaitable<void> start_processing_metrics(std::optional<double> start_time = std::nullopt);
  Awaitable<void> stop_processing_metrics(std::optional<double> end_time = std::nullopt);
  Awaitable<void> start_llm_usage_metrics(const LLMTokenUsage& tokens);
  Awaitable<void> start_stt_usage_metrics(const STTUsage& usage);
  Awaitable<void> start_tts_usage_metrics(const std::string& text);
  Awaitable<void> start_text_aggregation_metrics();
  Awaitable<void> stop_text_aggregation_metrics();
  Awaitable<void> stop_all_metrics();

  /// Connects and does slow start-up work. Pipelines set processors up concurrently.
  virtual Awaitable<void> setup(const FrameProcessorSetup& setup);
  Awaitable<void> cleanup() override;

  /// Links this processor to the next one.
  void link(FrameProcessor* processor);

  BaseClock& get_clock() const;

  /// Queues a frame for processing.
  virtual Awaitable<void> queue_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream,
                                      FrameCallback callback = nullptr);

  Awaitable<void> pause_processing_frames();
  Awaitable<void> pause_processing_system_frames();
  Awaitable<void> resume_processing_frames();
  Awaitable<void> resume_processing_system_frames();
  /// Holds incoming frames until `ready` finishes or `timeout` elapses.
  Awaitable<void> pause_processing_all_frames_until(std::function<Awaitable<void>()> ready,
                                                    double timeout = PAUSE_UNTIL_READY_TIMEOUT_SECS);

  /// Processes a frame. Subclasses override and call the base first.
  virtual Awaitable<void> process_frame(FramePtr frame, FrameDirection direction);

  /// Creates an ErrorFrame and pushes it upstream.
  Awaitable<void> push_error(const std::string& error_msg, std::exception_ptr exception = nullptr,
                             bool fatal = false, std::optional<ErrorCategory> category = std::nullopt,
                             bool force_treat_as_permanent = false);
  virtual Awaitable<void> push_error_frame(std::shared_ptr<ErrorFrame> error, bool force_treat_as_permanent = false);

  /// Pushes a frame to the next (downstream) or previous (upstream) processor.
  virtual Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream);

  /// Broadcasts an InterruptionFrame both upstream and downstream.
  Awaitable<void> broadcast_interruption();
  /// Creates two frames with `make()` and pushes one each way.
  Awaitable<void> broadcast_frame(const std::function<FramePtr()>& make);
  template <typename T, typename... Args>
  Awaitable<void> broadcast_frame(Args... args) {
    co_await broadcast_frame([args...]() -> FramePtr { return std::make_shared<T>(args...); });
  }
  /// Broadcasts copies of an existing frame (fresh ids) both ways.
  Awaitable<void> broadcast_frame_instance(const FramePtr& frame);

  /// Whether a frame passing `test` is waiting in the process queue.
  bool has_queued_frame(const FrameTypeTest& test) const;
  /// How many queued frames `FrameProcessorOptions::keep_latest` has replaced with newer ones so far.
  uint64_t dropped_frames() const { return dropped_frames_; }

  /// Hold the StartFrame until `setup_finished()` (called by pipelines).
  void setup_started();
  void setup_finished();

 protected:
  /// Classifies exceptions this processor knows the shape of.
  virtual std::optional<ErrorCategory> classify_error(const std::exception_ptr& e) { return std::nullopt; }

  /// Cancels in-progress processing and drops queued interruptible frames.
  virtual Awaitable<void> start_interruption();
  /// Stops processing `frame` if it is the one in progress, leaving the queue.
  Awaitable<bool> cancel_frame_in_progress(const FramePtr& frame);

  bool cancelling_ = false;

 private:
  struct QueueItem {
    FramePtr frame;
    FrameDirection direction;
    FrameCallback callback;
  };

  /// StartFrame first, then system frames, then the rest; each tier in arrival order.
  class InputQueue {
   public:
    explicit InputQueue(FrameTypeTest keep_latest = {}) : keep_latest_(std::move(keep_latest)) {}
    /// Returns how many older queued frames the new one replaced (see `keep_latest`).
    size_t put(QueueItem item);
    Awaitable<QueueItem> get();

   private:
    FrameTypeTest keep_latest_;
    std::deque<QueueItem> start_, system_, other_;
    Condition cond_;
  };

  /// Non-system frames, dropped by interruptions unless uninterruptible.
  class ProcessQueue {
   public:
    void put(QueueItem item);
    Awaitable<QueueItem> get();
    void reset();
    bool has_frame(const FrameTypeTest& test) const;

   private:
    std::deque<QueueItem> items_;
    Condition cond_;
  };

  Awaitable<void> internal_push_frame(FramePtr frame, FrameDirection direction);
  Awaitable<void> process_one(FramePtr frame, FrameDirection direction, FrameCallback callback);
  Awaitable<void> input_frame_task_handler();
  Awaitable<void> process_frame_task_handler();
  Awaitable<void> pause_watcher_handler(std::function<Awaitable<void>()> ready, double timeout);
  Awaitable<void> cancel_pause_watcher();
  void maybe_create_input_task();
  void create_input_task();
  Awaitable<void> cancel_input_task();
  void create_process_task();
  void reset_process_task();
  Awaitable<void> cancel_process_task();

  FrameProcessor* prev_ = nullptr;
  FrameProcessor* next_ = nullptr;
  bool enable_direct_mode_;
  std::optional<FrameProcessorSetup> setup_;
  std::unique_ptr<FrameProcessorMetrics> metrics_;
  bool is_usable_ = true;

  bool should_block_system_frames_ = false;
  InputQueue input_queue_;
  std::atomic<uint64_t> dropped_frames_{0};
  std::shared_ptr<Event> input_event_;
  Task input_frame_task_;
  Task pause_watcher_task_;
  Event setup_done_;
  bool start_received_ = false;

  bool should_block_frames_ = false;
  ProcessQueue process_queue_;
  std::shared_ptr<Event> process_event_;
  Task process_frame_task_;
  FramePtr process_current_frame_;
};

/// Creates a processor held by shared_ptr.
template <typename T, typename... Args>
std::shared_ptr<T> make_processor(Args&&... args) {
  return std::make_shared<T>(std::forward<Args>(args)...);
}

}  // namespace pipecat
