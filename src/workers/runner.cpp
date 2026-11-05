#include "pipecat/workers/runner.hpp"

#include <csignal>
#include <format>
#include <random>

#include "pipecat/pipeline/worker.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

std::string random_runner_name() {
  std::random_device rd;
  return std::format("runner-{:08x}", rd());
}

}  // namespace

WorkerRunner::WorkerRunner(Executor executor, Options options)
    : BaseObject(options.name ? *options.name : random_runner_name()),
      task_manager_(executor),
      bus_(options.bus ? std::move(options.bus) : std::make_unique<AsyncQueueBus>()),
      registry_(name()),
      handle_sigint_(options.handle_sigint),
      handle_sigterm_(options.handle_sigterm) {
  register_event_handler("on_ready");
  register_event_handler("on_error");
}

WorkerRunner::~WorkerRunner() = default;

std::shared_ptr<BaseWorker> WorkerRunner::get_worker(const std::string& name) const {
  auto it = entries_.find(name);
  return it == entries_.end() ? nullptr : it->second.worker;
}

Awaitable<void> WorkerRunner::add_workers(std::vector<std::shared_ptr<BaseWorker>> workers) {
  for (auto& worker : workers) {
    if (entries_.contains(worker->name())) {
      logger::error("WorkerRunner '{}': worker '{}' already exists, skipping", name(), worker->name());
      continue;
    }
    // Subscribing eagerly means workers added later listen before earlier
    // workers emit their first messages.
    co_await worker->attach(registry_, *bus_, *this);
    co_await registry_.watch(worker->name(), name(), [this](const WorkerReadyData& d) { return on_local_worker_ready(d); });
    auto& entry = entries_[worker->name()];
    entry.worker = worker;
    logger::debug("WorkerRunner '{}': added worker '{}'", name(), worker->name());
    if (running_) start_worker(entry);
  }
}

Awaitable<void> WorkerRunner::add_worker(std::shared_ptr<BaseWorker> worker) {
  std::vector<std::shared_ptr<BaseWorker>> workers{std::move(worker)};
  co_await add_workers(std::move(workers));
}

Awaitable<void> WorkerRunner::run(bool auto_end) {
  logger::debug("WorkerRunner '{}': started running", name());
  auto_end_ = auto_end;
  shutdown_event_.clear();

  co_await setup_session();
  co_await call_event_handler("on_ready");

  std::exception_ptr error;
  try {
    co_await shutdown_event_.wait();
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    // Cancelled from outside: still tear everything down.
    co_await asio::this_coro::reset_cancellation_state();
    cancel_reason_ = "runner cancelled";
  }

  co_await cancel_spawned_workers();
  co_await cleanup();
  if (signals_) {
    signals_->cancel();
    signals_.reset();
  }
  co_await bus_->stop();
  running_ = false;

  auto dangling = task_manager_.current_tasks();
  if (!dangling.empty()) {
    std::string names;
    for (auto& t : dangling) names += t->name + " ";
    logger::warning("{} dangling tasks detected: {}", name(), names);
  }
  logger::debug("WorkerRunner '{}': finished running", name());
}

Awaitable<void> WorkerRunner::stop_when_done() {
  logger::debug("WorkerRunner '{}': scheduled to stop when all workers are done", name());
  for (auto& [_, e] : entries_) {
    if (auto pw = std::dynamic_pointer_cast<PipelineWorker>(e.worker); pw && !pw->parent()) co_await pw->stop_when_done();
  }
}

Awaitable<void> WorkerRunner::end(std::optional<std::string> reason) {
  if (shutdown_event_.is_set()) co_return;
  logger::debug("WorkerRunner '{}': ending gracefully (reason={})", name(), reason.value_or("None"));
  // Let the workers drain before shutting down; shutting down first would
  // cancel them mid-drain.
  auto running = co_await finish_running_workers<BusEndWorkerMessage>(reason);
  for (auto* e : running)
    if (e->runner_task) co_await wait_task(e->runner_task);
  shutdown_event_.set();
}

Awaitable<void> WorkerRunner::cancel(std::optional<std::string> reason) {
  if (shutdown_event_.is_set()) co_return;
  logger::debug("WorkerRunner '{}': cancelling (reason={})", name(), reason.value_or("None"));
  cancel_reason_ = reason;
  shutdown_event_.set();
}

Awaitable<void> WorkerRunner::on_bus_message(BusMessagePtr message) {
  if (message->source == name()) co_return;
  if (auto* e = message_cast<BusEndMessage>(message)) {
    create_task(end(e->reason), "end");
  } else if (auto* c = message_cast<BusCancelMessage>(message)) {
    create_task(cancel(c->reason), "cancel");
  } else if (auto* a = message_cast<BusAddWorkerMessage>(message); a && a->worker) {
    co_await add_worker(a->worker);
  } else if (auto* r = message_cast<BusWorkerRegistryMessage>(message)) {
    co_await handle_worker_registry(*r);
  }
}

Awaitable<void> WorkerRunner::setup_session() {
  if (running_) co_return;
  co_await BaseObject::setup(task_manager_);
  co_await bus_->setup(task_manager_);

  if (handle_sigint_ || handle_sigterm_) {
    signals_ = std::make_unique<asio::signal_set>(task_manager_.executor());
    if (handle_sigint_) signals_->add(SIGINT);
    if (handle_sigterm_) signals_->add(SIGTERM);
    signals_->async_wait([this](error_code ec, int) {
      if (ec) return;
      logger::warning("WorkerRunner '{}': interruption detected, cancelling.", name());
      create_task(cancel("interrupt signal"), "sig_cancel");
    });
  }

  co_await bus_->subscribe(*this);
  co_await bus_->start();
  running_ = true;
  for (auto& [_, entry] : entries_) start_worker(entry);
}

void WorkerRunner::start_worker(Entry& entry) {
  logger::debug("WorkerRunner '{}': starting worker '{}'", name(), entry.worker->name());
  entry.runner_task = create_task(run_worker(entry.worker), "task_" + entry.worker->name());
}

Awaitable<void> WorkerRunner::run_worker(std::shared_ptr<BaseWorker> worker) {
  std::exception_ptr error;
  try {
    co_await worker->run(WorkerParams{&task_manager_});
  } catch (...) {
    error = std::current_exception();
  }
  if (error && !is_cancellation(error)) {
    logger::error("WorkerRunner '{}': worker '{}' failed: {}", name(), worker->name(), exception_message(error));
  }
  // End the runner once every root worker has finished. This worker's task
  // is still running (we're inside it), so it is excluded.
  if (auto_end_ && !worker->parent()) {
    bool others_running = false;
    for (auto& [_, e] : entries_) {
      if (!e.worker->parent() && e.worker != worker && e.runner_task && !e.runner_task->done) others_running = true;
    }
    if (!others_running) shutdown_event_.set();
  }
}

Awaitable<void> WorkerRunner::on_local_worker_ready(const WorkerReadyData& data) {
  if (data.runner != name()) co_return;
  auto it = entries_.find(data.worker_name);
  if (it == entries_.end() || it->second.worker->parent()) co_return;
  co_await send_registry();
}

Awaitable<void> WorkerRunner::send_registry() {
  std::vector<WorkerRegistryEntry> workers;
  for (auto& [_, e] : entries_) {
    if (!e.worker->started_at()) continue;
    workers.push_back({e.worker->name(), e.worker->parent(), e.worker->active(), e.worker->bridged(),
                       e.worker->started_at()});
  }
  if (!workers.empty()) co_await bus_->send(std::make_shared<BusWorkerRegistryMessage>(name(), name(), workers));
}

Awaitable<void> WorkerRunner::handle_worker_registry(const BusWorkerRegistryMessage& message) {
  for (auto& w : message.workers) co_await registry_.register_worker({w.name, message.runner});
  if (!known_runners_.contains(message.runner)) {
    known_runners_.insert(message.runner);
    logger::debug("WorkerRunner '{}': new runner '{}', sending our registry back", name(), message.runner);
    co_await send_registry();
  }
}

template <typename Message>
Awaitable<std::vector<WorkerRunner::Entry*>> WorkerRunner::finish_running_workers(std::optional<std::string> reason) {
  std::vector<Entry*> running;
  for (auto& [_, e] : entries_)
    if (!e.runner_task || !e.runner_task->done) running.push_back(&e);
  for (auto* e : running) {
    if (!e->worker->parent()) co_await bus_->send(std::make_shared<Message>(name(), e->worker->name(), reason));
  }
  co_return running;
}

Awaitable<void> WorkerRunner::cancel_spawned_workers() {
  auto running = co_await finish_running_workers<BusCancelWorkerMessage>(cancel_reason_.value_or("runner exiting"));
  for (auto* e : running)
    if (e->runner_task) co_await wait_task(e->runner_task);
}

void run_main(std::function<Awaitable<void>()> main) {
  asio::io_context ctx;
  std::exception_ptr error;
  asio::co_spawn(ctx, main(), [&](std::exception_ptr e) { error = e; });
  ctx.run();
  if (error) std::rethrow_exception(error);
}

}  // namespace pipecat
