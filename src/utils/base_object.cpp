#include "pipecat/utils/base_object.hpp"

#include <format>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

#include "pipecat/frames/frames.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

std::string default_object_name(const char* cls) {
  static std::mutex mutex;
  static std::unordered_map<std::string, uint64_t> counts;
  std::lock_guard lock(mutex);
  return std::format("{}#{}", cls, counts[cls]++);
}

BaseObject::BaseObject(std::string name) : id_(obj_id()), name_(std::move(name)) {}

TaskManager& BaseObject::task_manager() const {
  if (!task_manager_) throw std::runtime_error(name_ + ": TaskManager is not initialized.");
  return *task_manager_;
}

Awaitable<void> BaseObject::setup(TaskManager& task_manager) {
  task_manager_ = &task_manager;
  co_return;
}

Awaitable<void> BaseObject::cleanup() {
  // An event handler that calls cleanup() can't wait for itself; it is not
  // tracked separately, so only wait while other handlers are running.
  if (running_event_tasks_ > 0) logger::debug("{}: waiting on event handlers to finish...", name_);
  while (running_event_tasks_ > 0) co_await event_tasks_done_.wait();
}

Task BaseObject::create_task(Awaitable<void> coro, const std::string& name) {
  return task_manager().create_task(std::move(coro), name_ + "::" + name);
}

Awaitable<void> BaseObject::cancel_task(Task task, std::optional<Seconds> timeout) {
  co_await task_manager().cancel_task(std::move(task), timeout);
}

void BaseObject::register_event_handler(const std::string& event, bool sync) {
  if (events_.contains(event)) {
    logger::warning("{}: event handler {} already registered", name_, event);
    return;
  }
  events_[event].sync = sync;
}

void BaseObject::remove_event_handler(const std::string& event, uint64_t handler_id) {
  auto it = events_.find(event);
  if (it == events_.end()) return;
  std::erase_if(it->second.handlers, [&](const Handler& h) { return h.id == handler_id; });
}

bool BaseObject::has_event_handlers(const std::string& event) const {
  auto it = events_.find(event);
  return it != events_.end() && !it->second.handlers.empty();
}

void BaseObject::handle_event_exception(const std::string& event, const std::exception_ptr& e) {
  if (is_cancellation(e)) std::rethrow_exception(e);
  logger::error("{}: uncaught exception in event handler '{}': {}", name_, event, exception_message(e));
}

void BaseObject::spawn_event_task(Executor ex, const std::string& event, Awaitable<void> coro) {
  ++running_event_tasks_;
  auto run = [](BaseObject* self, std::string event, Awaitable<void> coro) -> Awaitable<void> {
    std::exception_ptr error;
    try {
      co_await std::move(coro);
    } catch (...) {
      error = std::current_exception();
    }
    if (error && !is_cancellation(error)) self->handle_event_exception(event, error);
    if (--self->running_event_tasks_ == 0) self->event_tasks_done_.notify_all();
  };
  asio::co_spawn(ex, run(this, event, std::move(coro)), asio::detached);
}

}  // namespace pipecat
