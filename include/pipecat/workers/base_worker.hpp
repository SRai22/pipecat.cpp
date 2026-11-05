// The top-level runnable unit.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/bus/bus.hpp"
#include "pipecat/registry/registry.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class WorkerRunner;

struct WorkerParams {
  TaskManager* task_manager = nullptr;
};

/// Result of a job request: the worker's status and response.
struct JobResult {
  std::string worker_name;
  JobStatus status = JobStatus::Completed;
  std::optional<boost::json::object> response;
};

/// A job handler: receives the request payload, returns the response.
using JobHandler = std::function<Awaitable<std::optional<boost::json::object>>(const BusJobRequestMessage&)>;

/// Abstract base of all workers.
///
/// A worker is attached to a runner's bus and registry, registers itself as
/// ready when it starts, and reacts to lifecycle messages (activate,
/// deactivate, end, cancel). The default `run()` serves bus-only workers: it
/// waits until `stop()` is called.
///
/// Workers can answer jobs (`register_job()`) and request them from other
/// workers (`request_job()`).
///
/// Events:
/// - on_activated(std::optional<json::object>), on_deactivated()
/// - on_bus_message(BusMessagePtr)
/// - on_worker_ready(WorkerReadyData), on_worker_failed(WorkerErrorData)
class BaseWorker : public BaseObject, public BusSubscriber, public std::enable_shared_from_this<BaseWorker> {
 public:
  explicit BaseWorker(std::optional<std::string> name = std::nullopt, bool active = true,
                      const char* type_name = "BaseWorker");
  ~BaseWorker() override;

  const std::string& subscriber_name() const override { return name(); }

  WorkerBus& bus() const;
  WorkerRegistry& registry() const;
  WorkerRunner& worker_runner() const;
  bool active() const { return active_; }
  const std::optional<boost::json::object>& activation_args() const { return activation_args_; }
  const std::optional<std::string>& parent() const { return parent_; }
  std::optional<double> started_at() const { return started_at_; }
  virtual bool bridged() const { return false; }
  const std::vector<std::shared_ptr<BaseWorker>>& children() const { return children_; }

  /// Attaches to a runner's registry and bus and subscribes to the bus.
  Awaitable<void> attach(WorkerRegistry& registry, WorkerBus& bus, WorkerRunner& runner);
  Awaitable<void> cleanup() override;

  /// Runs until the worker finishes.
  virtual Awaitable<void> run(WorkerParams params);
  /// Marks the worker started, registers it and activates it if requested.
  Awaitable<void> start();
  /// Cancels its jobs and signals that this worker has stopped.
  Awaitable<void> stop();
  /// Asks the runner to end the session gracefully.
  virtual Awaitable<void> end(std::optional<std::string> reason = std::nullopt);
  /// Asks the runner to cancel the session.
  virtual Awaitable<void> cancel(std::optional<std::string> reason = std::nullopt);
  /// Waits for this worker to finish.
  Awaitable<void> wait();
  bool finished() const { return finished_event_.is_set(); }

  virtual Awaitable<void> on_activated(const std::optional<boost::json::object>& args) { co_return; }
  virtual Awaitable<void> on_deactivated() { co_return; }
  virtual Awaitable<void> on_worker_ready(const WorkerReadyData& data) { co_return; }
  virtual Awaitable<void> on_worker_failed(const WorkerErrorData& data) { co_return; }
  /// Called for job requests no registered handler answers. The default
  /// responds `Failed`; overrides answer with `send_job_response()`.
  virtual Awaitable<void> on_job_request(std::shared_ptr<BusJobRequestMessage> message);
  /// Called when a requester cancels one of this worker's jobs.
  virtual Awaitable<void> on_job_cancelled(const BusJobCancelMessage& message) { co_return; }

  bool accepts_bus_message(const BusMessagePtr& message) override;
  Awaitable<void> on_bus_message(BusMessagePtr message) override;

  Awaitable<void> send_bus_message(BusMessagePtr message);
  Awaitable<void> send_bus_error_message(const std::string& error);

  /// Registers child workers, whose end and cancel this worker manages.
  Awaitable<void> add_workers(std::vector<std::shared_ptr<BaseWorker>> workers, bool watch = true);
  virtual Awaitable<void> activate_worker(const std::string& worker_name,
                                          std::optional<boost::json::object> args = std::nullopt,
                                          bool deactivate_self = false);
  Awaitable<void> deactivate_worker(const std::string& worker_name);
  /// `on_worker_ready` fires once each named worker registers.
  Awaitable<void> watch_workers(const std::vector<std::string>& worker_names);

  //
  // Jobs
  //

  /// Answers job requests named `job_name` (empty matches unnamed requests).
  /// A sequential job runs one request at a time.
  void register_job(const std::string& job_name, JobHandler handler, bool sequential = false);
  /// Sends a job to `worker_name` and waits for its response.
  Awaitable<JobResult> request_job(const std::string& worker_name, std::optional<std::string> job_name = std::nullopt,
                                   std::optional<boost::json::object> payload = std::nullopt,
                                   std::optional<Seconds> timeout = std::nullopt);
  /// Sends a job to several workers and waits for all their responses.
  Awaitable<std::vector<JobResult>> request_job_group(const std::vector<std::string>& worker_names,
                                                      std::optional<std::string> job_name = std::nullopt,
                                                      std::optional<boost::json::object> payload = std::nullopt,
                                                      std::optional<Seconds> timeout = std::nullopt);
  Awaitable<void> send_job_response(const std::string& job_id, JobStatus status,
                                    std::optional<boost::json::object> response = std::nullopt);
  Awaitable<void> send_job_update(const std::string& job_id, boost::json::object update);

 protected:
  virtual Awaitable<void> handle_worker_end(const BusEndWorkerMessage& message);
  virtual Awaitable<void> handle_worker_cancel(const BusCancelWorkerMessage& message);
  Awaitable<void> propagate_end_to_children(const BusEndWorkerMessage& message);
  Awaitable<void> propagate_cancel_to_children(const BusCancelWorkerMessage& message);
  void print_dangling_tasks();

  Event finished_event_;

 private:
  struct PendingJob {
    std::string worker_name;
    std::optional<JobResult> result;
    std::shared_ptr<Event> done;
  };
  struct JobRegistration {
    JobHandler handler;
    bool sequential;
    std::shared_ptr<Event> idle;  ///< Set while no sequential request is running.
  };

  Awaitable<void> register_ready();
  Awaitable<void> maybe_activate();
  Awaitable<void> on_watched_worker_ready(const WorkerReadyData& data);
  Awaitable<void> handle_job_request(std::shared_ptr<BusJobRequestMessage> message);
  Awaitable<void> run_job_handler(std::shared_ptr<BusJobRequestMessage> message);
  void handle_job_response(const std::string& source, const std::string& job_id, JobStatus status,
                           std::optional<boost::json::object> response);

  WorkerBus* bus_ = nullptr;
  WorkerRegistry* registry_ = nullptr;
  WorkerRunner* runner_ = nullptr;
  bool active_;
  bool pending_activation_;
  std::optional<boost::json::object> activation_args_;
  std::optional<std::string> parent_;
  std::vector<std::shared_ptr<BaseWorker>> children_;
  std::optional<double> started_at_;
  TaskManager* own_task_manager_ = nullptr;

  std::map<std::string, JobRegistration> job_handlers_;
  std::map<std::string, std::shared_ptr<BusJobRequestMessage>> active_jobs_;
  std::map<std::string, Task> job_handler_tasks_;
  std::map<std::string, std::vector<std::shared_ptr<PendingJob>>> pending_jobs_;
};

}  // namespace pipecat
