#include "pipecat/workers/base_worker.hpp"

#include <format>
#include <stdexcept>

#include "pipecat/frames/frames.hpp"
#include "pipecat/workers/runner.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

BaseWorker::BaseWorker(std::optional<std::string> name, bool active, const char* type_name)
    : BaseObject(name ? *name : default_object_name(type_name)), active_(active), pending_activation_(active) {
  register_event_handler("on_activated");
  register_event_handler("on_deactivated");
  register_event_handler("on_bus_message");
  register_event_handler("on_worker_ready");
  register_event_handler("on_worker_failed");
}

BaseWorker::~BaseWorker() = default;

WorkerBus& BaseWorker::bus() const {
  if (!bus_) throw std::runtime_error(name() + ": not attached to a bus");
  return *bus_;
}

WorkerRegistry& BaseWorker::registry() const {
  if (!registry_) throw std::runtime_error(name() + ": not attached to a registry");
  return *registry_;
}

WorkerRunner& BaseWorker::worker_runner() const {
  if (!runner_) throw std::runtime_error(name() + ": not attached to a runner");
  return *runner_;
}

Awaitable<void> BaseWorker::attach(WorkerRegistry& registry, WorkerBus& bus, WorkerRunner& runner) {
  registry_ = &registry;
  bus_ = &bus;
  runner_ = &runner;
  co_await bus.subscribe(*this);
}

Awaitable<void> BaseWorker::cleanup() {
  co_await BaseObject::cleanup();
  co_await stop();
}

Awaitable<void> BaseWorker::run(WorkerParams params) {
  co_await BaseObject::setup(*params.task_manager);
  co_await start();
  std::exception_ptr error;
  try {
    co_await finished_event_.wait();
  } catch (...) {
    error = std::current_exception();
  }
  if (error) co_await asio::this_coro::reset_cancellation_state();
  co_await stop();
  print_dangling_tasks();
}

Awaitable<void> BaseWorker::start() {
  started_at_ = unix_time();
  co_await register_ready();
  co_await maybe_activate();
}

Awaitable<void> BaseWorker::stop() {
  for (auto& [job_id, pending] : pending_jobs_) {
    for (auto& p : pending) {
      if (!p->result) {
        co_await send_bus_message(std::make_shared<BusJobCancelMessage>(name(), p->worker_name, job_id,
                                                                         "worker '" + name() + "' stopped"));
        p->result = JobResult{p->worker_name, JobStatus::Cancelled, std::nullopt};
        p->done->set();
      }
    }
  }
  pending_jobs_.clear();
  auto jobs = active_jobs_;
  for (auto& [job_id, _] : jobs) co_await send_job_response(job_id, JobStatus::Cancelled);
  auto tasks = job_handler_tasks_;
  for (auto& [_, task] : tasks) co_await cancel_task(task);
  job_handler_tasks_.clear();
  finished_event_.set();
}

Awaitable<void> BaseWorker::end(std::optional<std::string> reason) {
  co_await send_bus_message(std::make_shared<BusEndMessage>(name(), reason));
}

Awaitable<void> BaseWorker::cancel(std::optional<std::string> reason) {
  co_await send_bus_message(std::make_shared<BusCancelMessage>(name(), reason));
}

Awaitable<void> BaseWorker::wait() { co_await finished_event_.wait(); }

bool BaseWorker::accepts_bus_message(const BusMessagePtr& m) {
  return active_ || message_cast<BusActivateWorkerMessage>(m) || message_cast<BusDeactivateWorkerMessage>(m) ||
         message_cast<BusEndWorkerMessage>(m) || message_cast<BusCancelWorkerMessage>(m);
}

Awaitable<void> BaseWorker::on_bus_message(BusMessagePtr message) {
  if (message_cast<BusFrameMessage>(message)) co_return;
  if (message->target && *message->target != name()) co_return;

  if (auto* e = message_cast<BusWorkerErrorMessage>(message)) {
    for (auto& c : children_) {
      if (c->name() == e->source) {
        WorkerErrorData data{e->source, e->error};
        co_await on_worker_failed(data);
        co_await call_event_handler("on_worker_failed", data);
      }
    }
  } else if (auto* le = message_cast<BusWorkerLocalErrorMessage>(message)) {
    for (auto& c : children_) {
      if (c->name() == le->source) {
        WorkerErrorData data{le->source, le->error};
        co_await on_worker_failed(data);
        co_await call_event_handler("on_worker_failed", data);
      }
    }
  } else if (auto* a = message_cast<BusActivateWorkerMessage>(message)) {
    activation_args_ = a->args;
    pending_activation_ = true;
    co_await maybe_activate();
  } else if (message_cast<BusDeactivateWorkerMessage>(message)) {
    logger::debug("Worker '{}': deactivated", name());
    active_ = false;
    activation_args_.reset();
    co_await on_deactivated();
    co_await call_event_handler("on_deactivated");
  } else if (auto* end = message_cast<BusEndWorkerMessage>(message)) {
    co_await handle_worker_end(*end);
  } else if (auto* c = message_cast<BusCancelWorkerMessage>(message)) {
    co_await handle_worker_cancel(*c);
  } else if (message_cast<BusJobRequestMessage>(message)) {
    co_await handle_job_request(std::static_pointer_cast<BusJobRequestMessage>(message));
  } else if (auto* r = message_cast<BusJobResponseMessage>(message)) {
    handle_job_response(r->source, r->job_id, r->status, r->response);
  } else if (auto* ru = message_cast<BusJobResponseUrgentMessage>(message)) {
    handle_job_response(ru->source, ru->job_id, ru->status, ru->response);
  } else if (auto* jc = message_cast<BusJobCancelMessage>(message)) {
    if (auto it = job_handler_tasks_.find(jc->job_id); it != job_handler_tasks_.end()) {
      auto task = it->second;
      job_handler_tasks_.erase(it);
      co_await cancel_task(task);
    }
    co_await on_job_cancelled(*jc);
    if (active_jobs_.contains(jc->job_id)) co_await send_job_response(jc->job_id, JobStatus::Cancelled);
  }
  co_await call_event_handler("on_bus_message", message);
}

Awaitable<void> BaseWorker::send_bus_message(BusMessagePtr message) {
  if (bus_) co_await bus_->send(std::move(message));
}

Awaitable<void> BaseWorker::send_bus_error_message(const std::string& error) {
  if (parent_) {
    co_await send_bus_message(std::make_shared<BusWorkerLocalErrorMessage>(name(), error));
  } else {
    co_await send_bus_message(std::make_shared<BusWorkerErrorMessage>(name(), error));
  }
}

Awaitable<void> BaseWorker::add_workers(std::vector<std::shared_ptr<BaseWorker>> workers, bool watch) {
  std::vector<std::string> added;
  for (auto& w : workers) {
    if (w->parent_) {
      logger::warning("Worker '{}' already has parent '{}', skipping", w->name(), *w->parent_);
      continue;
    }
    w->parent_ = name();
    children_.push_back(w);
    added.push_back(w->name());
    co_await send_bus_message(std::make_shared<BusAddWorkerMessage>(name(), w));
  }
  if (watch && !added.empty()) co_await watch_workers(added);
}

Awaitable<void> BaseWorker::activate_worker(const std::string& worker_name, std::optional<json::object> args,
                                            bool deactivate_self) {
  if (active_ && deactivate_self) {
    active_ = false;
    co_await deactivate_worker(name());
  }
  co_await send_bus_message(std::make_shared<BusActivateWorkerMessage>(name(), worker_name, std::move(args)));
}

Awaitable<void> BaseWorker::deactivate_worker(const std::string& worker_name) {
  co_await send_bus_message(std::make_shared<BusDeactivateWorkerMessage>(name(), worker_name));
}

Awaitable<void> BaseWorker::watch_workers(const std::vector<std::string>& worker_names) {
  if (!registry_) co_return;
  for (auto& n : worker_names) {
    logger::debug("Worker '{}': watching for worker '{}'", name(), n);
    co_await registry_->watch(n, name(), [this](const WorkerReadyData& d) { return on_watched_worker_ready(d); });
  }
}

Awaitable<void> BaseWorker::register_ready() {
  if (!registry_) co_return;
  auto msg = std::make_shared<BusWorkerReadyMessage>(name(), registry_->runner_name());
  msg->parent = parent_;
  msg->active = active_;
  msg->bridged = bridged();
  msg->started_at = started_at_;
  co_await send_bus_message(msg);
  co_await registry_->register_worker({name(), registry_->runner_name()});
}

Awaitable<void> BaseWorker::maybe_activate() {
  if (started_at_ && pending_activation_) {
    logger::debug("Worker '{}': activated", name());
    active_ = true;
    pending_activation_ = false;
    co_await on_activated(activation_args_);
    co_await call_event_handler("on_activated", activation_args_);
  }
}

Awaitable<void> BaseWorker::on_watched_worker_ready(const WorkerReadyData& data) {
  logger::debug("Worker '{}': worker '{}' ready", name(), data.worker_name);
  co_await on_worker_ready(data);
  co_await call_event_handler("on_worker_ready", data);
}

Awaitable<void> BaseWorker::handle_worker_end(const BusEndWorkerMessage& message) {
  logger::debug("Worker '{}': received end", name());
  co_await propagate_end_to_children(message);
  co_await stop();
}

Awaitable<void> BaseWorker::handle_worker_cancel(const BusCancelWorkerMessage& message) {
  logger::debug("Worker '{}': received cancel", name());
  co_await propagate_cancel_to_children(message);
  co_await stop();
}

Awaitable<void> BaseWorker::propagate_end_to_children(const BusEndWorkerMessage& message) {
  for (auto& c : children_)
    co_await send_bus_message(std::make_shared<BusEndWorkerMessage>(name(), c->name(), message.reason));
  for (auto& c : children_) co_await c->wait();
}

Awaitable<void> BaseWorker::propagate_cancel_to_children(const BusCancelWorkerMessage& message) {
  for (auto& c : children_)
    co_await send_bus_message(std::make_shared<BusCancelWorkerMessage>(name(), c->name(), message.reason));
}

void BaseWorker::print_dangling_tasks() {
  // Workers share the runner's task manager, which reports dangling tasks itself.
}

//
// Jobs
//

void BaseWorker::register_job(const std::string& job_name, JobHandler handler, bool sequential) {
  auto idle = std::make_shared<Event>();
  idle->set();
  job_handlers_[job_name] = {std::move(handler), sequential, idle};
}

Awaitable<void> BaseWorker::on_job_request(std::shared_ptr<BusJobRequestMessage> message) {
  logger::warning("Worker '{}': no handler for job '{}'", name(), message->job_name.value_or(""));
  co_await send_job_response(message->job_id, JobStatus::Failed,
                             json::object{{"error", "no handler for job '" + message->job_name.value_or("") + "'"}});
}

Awaitable<void> BaseWorker::handle_job_request(std::shared_ptr<BusJobRequestMessage> message) {
  active_jobs_[message->job_id] = message;
  if (!job_handlers_.contains(message->job_name.value_or(""))) {
    co_await on_job_request(message);
    co_return;
  }
  job_handler_tasks_[message->job_id] = create_task(run_job_handler(message), "job::" + message->job_id);
}

Awaitable<void> BaseWorker::run_job_handler(std::shared_ptr<BusJobRequestMessage> message) {
  auto& reg = job_handlers_[message->job_name.value_or("")];
  auto idle = reg.idle;
  if (reg.sequential) {
    while (!idle->is_set()) co_await idle->wait();
    idle->clear();
  }
  std::optional<json::object> response;
  std::exception_ptr error;
  try {
    response = co_await reg.handler(*message);
  } catch (...) {
    error = std::current_exception();
  }
  if (reg.sequential) idle->set();
  job_handler_tasks_.erase(message->job_id);
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    logger::error("Worker '{}': job '{}' failed: {}", name(), message->job_id, exception_message(error));
    co_await send_job_response(message->job_id, JobStatus::Error, json::object{{"error", exception_message(error)}});
  } else {
    co_await send_job_response(message->job_id, JobStatus::Completed, std::move(response));
  }
}

Awaitable<void> BaseWorker::send_job_response(const std::string& job_id, JobStatus status,
                                              std::optional<json::object> response) {
  auto it = active_jobs_.find(job_id);
  if (it == active_jobs_.end()) co_return;
  auto requester = it->second->source;
  active_jobs_.erase(it);
  auto msg = std::make_shared<BusJobResponseMessage>(name(), requester, job_id, status);
  msg->response = std::move(response);
  co_await send_bus_message(msg);
}

Awaitable<void> BaseWorker::send_job_update(const std::string& job_id, json::object update) {
  auto it = active_jobs_.find(job_id);
  if (it == active_jobs_.end()) co_return;
  auto msg = std::make_shared<BusJobUpdateMessage>(name(), it->second->source, job_id);
  msg->update = std::move(update);
  co_await send_bus_message(msg);
}

void BaseWorker::handle_job_response(const std::string& source, const std::string& job_id, JobStatus status,
                                     std::optional<json::object> response) {
  auto it = pending_jobs_.find(job_id);
  if (it == pending_jobs_.end()) return;
  for (auto& p : it->second) {
    if (p->worker_name == source && !p->result) {
      p->result = JobResult{source, status, std::move(response)};
      p->done->set();
    }
  }
}

Awaitable<JobResult> BaseWorker::request_job(const std::string& worker_name, std::optional<std::string> job_name,
                                             std::optional<json::object> payload, std::optional<Seconds> timeout) {
  std::vector<std::string> workers{worker_name};
  auto results = co_await request_job_group(workers, std::move(job_name), std::move(payload), timeout);
  co_return results.front();
}

Awaitable<std::vector<JobResult>> BaseWorker::request_job_group(const std::vector<std::string>& worker_names,
                                                                std::optional<std::string> job_name,
                                                                std::optional<json::object> payload,
                                                                std::optional<Seconds> timeout) {
  auto job_id = std::format("{}-job-{}", name(), obj_id());
  auto& pending = pending_jobs_[job_id];
  for (auto& w : worker_names) {
    auto p = std::make_shared<PendingJob>();
    p->worker_name = w;
    p->done = std::make_shared<Event>();
    pending.push_back(p);
  }
  auto jobs = pending;
  for (auto& w : worker_names) {
    auto msg = std::make_shared<BusJobRequestMessage>(name(), w, job_id);
    msg->job_name = job_name;
    msg->payload = payload;
    co_await send_bus_message(msg);
  }

  auto wait_all = [](std::vector<std::shared_ptr<PendingJob>> jobs) -> Awaitable<void> {
    for (auto& p : jobs) co_await p->done->wait();
  };
  bool timed_out = false;
  if (timeout) {
    try {
      co_await wait_for(wait_all(jobs), *timeout);
    } catch (const TimeoutError&) {
      timed_out = true;
    }
  } else {
    co_await wait_all(jobs);
  }
  if (timed_out) {
    for (auto& p : jobs) {
      if (!p->result) {
        co_await send_bus_message(std::make_shared<BusJobCancelMessage>(name(), p->worker_name, job_id, "timeout"));
        p->result = JobResult{p->worker_name, JobStatus::Cancelled, std::nullopt};
      }
    }
  }
  pending_jobs_.erase(job_id);
  std::vector<JobResult> results;
  for (auto& p : jobs) results.push_back(*p->result);
  co_return results;
}

}  // namespace pipecat
