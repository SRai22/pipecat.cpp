// The worker that runs a pipeline.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "pipecat/clocks/clocks.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker_observer.hpp"
#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/workers/base_worker.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr double HEARTBEAT_SECS = 1.0;
inline constexpr double HEARTBEAT_MONITOR_SECS = 10.0;
inline constexpr double IDLE_TIMEOUT_SECS = 300;
inline constexpr double CANCEL_TIMEOUT_SECS = 20.0;
inline constexpr double SETUP_TIMEOUT_SECS = 20.0;
inline constexpr double START_TIMEOUT_SECS = 20.0;

/// What a pipeline worker does when a processor can no longer do its job.
enum class ProcessorUnusablePolicy {
  Continue,  ///< Report the error and keep running.
  End,       ///< End gracefully, letting queued frames drain.
  Cancel,    ///< Cancel immediately.
};

/// Parameters passed to processors through the StartFrame.
struct PipelineParams {
  int audio_in_sample_rate = 16000;
  int audio_out_sample_rate = 24000;
  bool enable_heartbeats = false;
  bool enable_metrics = false;
  bool enable_usage_metrics = false;
  double heartbeats_period_secs = HEARTBEAT_SECS;
  double heartbeats_monitor_secs = HEARTBEAT_MONITOR_SECS;
  bool report_only_initial_ttfb = false;
  bool send_initial_empty_metrics = true;
  boost::json::object start_metadata;
};

struct PipelineWorkerOptions {
  std::optional<std::string> name;
  PipelineParams params;
  std::vector<std::shared_ptr<BaseObserver>> observers;
  bool active = true;
  bool cancel_on_idle_timeout = true;
  bool cancel_runner_on_idle_timeout = true;
  double cancel_timeout_secs = CANCEL_TIMEOUT_SECS;
  std::optional<double> idle_timeout_secs = IDLE_TIMEOUT_SECS;
  /// Frames whose activity keeps the pipeline from going idle.
  std::vector<FrameTypeTest> idle_timeout_frames;
  ProcessorUnusablePolicy processor_unusable_policy = ProcessorUnusablePolicy::Continue;
  double setup_timeout_secs = SETUP_TIMEOUT_SECS;
  double start_timeout_secs = START_TIMEOUT_SECS;
  std::unique_ptr<BaseClock> clock;
  std::shared_ptr<void> app_resources;
  /// Prepends an RTVIProcessor and adds its observer. (Python's PipelineTask does this by default;
  /// here it is opt-in.)
  bool enable_rtvi = false;
  /// What the RTVI observer reports to the client (for example `user_transcription_enabled = false`).
  /// Only used with `enable_rtvi`; the observer's defaults apply when unset.
  std::optional<RTVIObserverParams> rtvi_observer_params;
};

/// Runs a pipeline: pushes the StartFrame, the frames queued with
/// `queue_frame()`, and waits until an EndFrame, StopFrame or CancelFrame
/// reaches the end of the pipeline.
///
/// Events:
/// - on_pipeline_started(FramePtr), on_pipeline_finished(FramePtr)
/// - on_pipeline_error(std::shared_ptr<ErrorFrame>)
/// - on_pipeline_timeout(FramePtr), on_setup_timeout()
/// - on_frame_reached_upstream(FramePtr), on_frame_reached_downstream(FramePtr)
/// - on_heartbeat_timeout(), on_idle_timeout()
/// - on_pipeline_flushed(worker, PipelineFlushFrame): a flush finished its trip through the pipeline
class PipelineWorker : public BaseWorker {
 public:
  explicit PipelineWorker(FrameProcessorPtr pipeline, PipelineWorkerOptions options = {});
  ~PipelineWorker() override;

  const PipelineParams& params() const { return options_.params; }
  /// What the bot does in this session, as RTVI's `bot-ready` reports it: `metrics`, plus `audio_in`, `video_in`,
  /// `screen_in`, `audio_out` and `video_out` from the pipeline's transports. A key nothing reports is left out.
  boost::json::object capabilities() const;
  BasePipeline& pipeline() const { return *pipeline_; }
  std::shared_ptr<void> app_resources() const { return options_.app_resources; }
  FrameProcessorPtr rtvi() const { return rtvi_; }

  void add_observer(std::shared_ptr<BaseObserver> observer) { observer_->add_observer(std::move(observer)); }
  Awaitable<void> remove_observer(const std::shared_ptr<BaseObserver>& o) { co_await observer_->remove_observer(o); }

  void set_reached_upstream_filter(std::vector<FrameTypeTest> types) { reached_upstream_ = std::move(types); }
  void set_reached_downstream_filter(std::vector<FrameTypeTest> types) { reached_downstream_ = std::move(types); }
  void add_reached_upstream_filter(std::vector<FrameTypeTest> types);
  void add_reached_downstream_filter(std::vector<FrameTypeTest> types);

  bool has_finished() const { return finished_; }

  /// Ends the pipeline once the frames queued so far are processed.
  Awaitable<void> stop_when_done();
  /// Drains the pipeline, then asks the runner to end the session.
  Awaitable<void> end(std::optional<std::string> reason = std::nullopt) override;
  Awaitable<void> activate_worker(const std::string& worker_name,
                                  std::optional<boost::json::object> args = std::nullopt,
                                  bool deactivate_self = false) override;
  /// Cancels the pipeline.
  Awaitable<void> cancel(std::optional<std::string> reason = std::nullopt) override;

  Awaitable<void> run(WorkerParams params) override;

  /// Queues a frame: downstream frames enter at the start, upstream ones at the end.
  virtual Awaitable<void> queue_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream);
  Awaitable<void> queue_frames(std::vector<FramePtr> frames, FrameDirection direction = FrameDirection::Downstream);

  /// Waits until every frame queued before the call has been processed.
  /// Returns false if the pipeline made no progress for `timeout` seconds. Pass `probe` to know its
  /// `flush_id` (to match it in `on_pipeline_flushed`); its `event` and `origin` are set here.
  Awaitable<bool> flush_pipeline(double timeout = 5.0, std::shared_ptr<PipelineFlushFrame> probe = nullptr);

  Awaitable<void> on_bus_message(BusMessagePtr message) override;

 protected:
  Awaitable<void> handle_worker_end(const BusEndWorkerMessage& message) override;
  Awaitable<void> handle_worker_cancel(const BusCancelWorkerMessage& message) override;

 private:
  Awaitable<void> drain_pipeline();
  Awaitable<void> internal_cancel(std::optional<std::string> reason = std::nullopt);
  Awaitable<bool> setup_within_timeout(WorkerParams params);
  Awaitable<void> internal_setup(WorkerParams params);
  Awaitable<void> run_pipeline_setup(FrameProcessorSetup setup);
  Awaitable<void> watch_pipeline_setup();
  Awaitable<void> start_pipeline();
  Awaitable<bool> wait_for_pipeline_start(FramePtr frame);
  Awaitable<void> wait_for_pipeline_end(FramePtr frame);
  Awaitable<void> process_push_queue();
  Awaitable<void> internal_cleanup(bool cleanup_pipeline);
  Awaitable<void> cancel_children();
  Awaitable<void> cancel_tasks();
  Awaitable<void> source_push_frame(FramePtr frame, FrameDirection direction);
  Awaitable<void> sink_push_frame(FramePtr frame, FrameDirection direction);
  Awaitable<void> handle_unusable_processor(FrameProcessor* processor);
  Awaitable<void> advance_flush_probe(std::shared_ptr<PipelineFlushFrame> frame, bool at_sink);
  Awaitable<void> heartbeat_push_handler();
  Awaitable<void> heartbeat_monitor_handler();
  Awaitable<void> idle_monitor_handler();
  Awaitable<bool> idle_timeout_detected();
  std::shared_ptr<MetricsFrame> initial_metrics_frame();

  PipelineWorkerOptions options_;
  FrameProcessorPtr user_pipeline_;
  FrameProcessorPtr rtvi_;
  std::shared_ptr<PipelineSource> source_;
  std::shared_ptr<PipelineSink> sink_;
  std::shared_ptr<Pipeline> pipeline_;
  std::shared_ptr<WorkerObserver> observer_;
  std::unique_ptr<BaseClock> clock_;

  bool finished_ = false;
  bool cancelled_ = false;
  bool pipeline_set_up_ = false;
  bool pipeline_started_ok_ = false;
  Queue<FramePtr> push_queue_;
  Queue<std::shared_ptr<HeartbeatFrame>> heartbeat_queue_;
  Task process_push_task_;
  Task pipeline_setup_task_;
  Task pipeline_start_task_;
  Task setup_watch_task_;
  Task heartbeat_push_task_;
  Task heartbeat_monitor_task_;
  Task idle_monitor_task_;
  Event idle_event_;
  Event pipeline_start_event_;
  Event pipeline_end_event_;
  Event worker_finished_event_;
  std::vector<FrameTypeTest> reached_upstream_;
  std::vector<FrameTypeTest> reached_downstream_;
  std::set<FrameProcessor*> unusable_processors_;
  uint64_t frames_reaching_sink_ = 0;
  std::map<uint64_t, std::string> foreign_probes_;
  std::map<uint64_t, int> flush_progress_;
};

}  // namespace pipecat
