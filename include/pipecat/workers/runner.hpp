// High-level entry point that runs workers on a shared bus.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "pipecat/bus/bus.hpp"
#include "pipecat/registry/registry.hpp"
#include "pipecat/workers/base_worker.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct WorkerRunnerOptions {
  std::optional<std::string> name;
  /// Defaults to an in-process AsyncQueueBus.
  std::unique_ptr<WorkerBus> bus;
  bool handle_sigint = true;
  bool handle_sigterm = false;
};

/// Runs workers until they finish.
///
/// Owns the shared bus and registry and handles SIGINT (and optionally
/// SIGTERM) by cancelling. With `auto_end` (the default) the runner ends once
/// every root worker has finished.
///
/// Events: on_ready(), on_error(std::string)
class WorkerRunner : public BaseObject, public BusSubscriber {
 public:
  using Options = WorkerRunnerOptions;

  explicit WorkerRunner(Executor executor, Options options = {});
  ~WorkerRunner() override;

  const std::string& subscriber_name() const override { return name(); }
  WorkerBus& bus() const { return *bus_; }
  WorkerRegistry& registry() { return registry_; }
  /// The local worker with this name, or nullptr.
  std::shared_ptr<BaseWorker> get_worker(const std::string& name) const;

  /// Attaches workers to this runner. They start when the runner runs, or
  /// right away if it already is.
  Awaitable<void> add_workers(std::vector<std::shared_ptr<BaseWorker>> workers);
  Awaitable<void> add_worker(std::shared_ptr<BaseWorker> worker);

  /// Runs until every root worker finishes (`auto_end`) or until `end()` /
  /// `cancel()` is called.
  Awaitable<void> run(bool auto_end = true);

  /// Queues an EndFrame on every root pipeline worker.
  Awaitable<void> stop_when_done();
  /// Ends the session gracefully: every root worker drains and ends.
  Awaitable<void> end(std::optional<std::string> reason = std::nullopt);
  /// Cancels the session.
  Awaitable<void> cancel(std::optional<std::string> reason = std::nullopt);

  Awaitable<void> on_bus_message(BusMessagePtr message) override;

 private:
  struct Entry {
    std::shared_ptr<BaseWorker> worker;
    Task runner_task;
  };

  Awaitable<void> setup_session();
  void start_worker(Entry& entry);
  Awaitable<void> run_worker(std::shared_ptr<BaseWorker> worker);
  Awaitable<void> on_local_worker_ready(const WorkerReadyData& data);
  Awaitable<void> send_registry();
  Awaitable<void> handle_worker_registry(const BusWorkerRegistryMessage& message);
  template <typename Message>
  Awaitable<std::vector<Entry*>> finish_running_workers(std::optional<std::string> reason);
  Awaitable<void> cancel_spawned_workers();

  TaskManager task_manager_;
  std::unique_ptr<WorkerBus> bus_;
  WorkerRegistry registry_;
  std::map<std::string, Entry> entries_;
  std::set<std::string> known_runners_;
  bool running_ = false;
  bool auto_end_ = true;
  std::optional<std::string> cancel_reason_;
  Event shutdown_event_;
  bool handle_sigint_;
  bool handle_sigterm_;
  std::unique_ptr<asio::signal_set> signals_;
};

/// Runs `main` on a fresh io_context until it (and everything it spawned)
/// finishes, rethrowing its exception. The usual entry point of a bot.
void run_main(std::function<Awaitable<void>()> main);

}  // namespace pipecat
