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
  // A handler that calls cleanup() can't wait for itself (Python skips asyncio.current_task()). Each
  // handler runs on a strand of its own, which is the executor of everything it awaits.
  auto current = co_await asio::this_coro::executor;
  auto tasks = event_tasks_;
  auto others = [&] {
    std::vector<std::string> events;
    for (auto& [_, t] : tasks->running)
      if (t.strand != current) events.push_back(t.event);
    return events;
  };
  if (auto waiting = others(); !waiting.empty())
    logger::debug("{}: waiting on event handlers to finish {}...", name_, waiting.size());
  while (!others().empty()) co_await tasks->changed.wait();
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
  auto tasks = event_tasks_;
  auto id = ++tasks->next_id;
  Executor strand = asio::make_strand(ex);
  tasks->running.emplace(id, EventTasks::Running{event, strand});
  // Takes no `this`: the object may be gone by the time the handler finishes.
  auto run = [](std::shared_ptr<EventTasks> tasks, uint64_t id, std::string owner, std::string event,
                Awaitable<void> coro) -> Awaitable<void> {
    std::exception_ptr error;
    try {
      co_await std::move(coro);
    } catch (...) {
      error = std::current_exception();
    }
    if (error && !is_cancellation(error))
      logger::error("{}: uncaught exception in event handler '{}': {}", owner, event, exception_message(error));
    tasks->running.erase(id);
    tasks->changed.notify_all();
  };
  asio::co_spawn(strand, run(tasks, id, name_, event, std::move(coro)), asio::detached);
}

}  // namespace pipecat
