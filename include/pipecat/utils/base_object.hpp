// Base class for pipecat objects: identity, name, task management and events.
#pragma once

#include <any>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/logger.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// "<cls>#<n>", n counting the objects named after `cls`.
std::string default_object_name(const char* cls);

namespace detail {
template <typename F>
struct handler_traits : handler_traits<decltype(&F::operator())> {};
template <typename C, typename R, typename... Args>
struct handler_traits<R (C::*)(Args...) const> {
  using result = R;
  using function = std::function<Awaitable<void>(std::decay_t<Args>...)>;
};
template <typename C, typename R, typename... Args>
struct handler_traits<R (C::*)(Args...)> : handler_traits<R (C::*)(Args...) const> {};
}  // namespace detail

/// Identity, naming, task management and named events.
///
/// Events are registered by the class that fires them and handled by
/// callables added with `add_event_handler`. A handler takes exactly the
/// argument types the event is fired with (documented on each class) and
/// returns `Awaitable<void>` or `void`. Unlike Python, the object is not passed
/// to the handler: capture it if needed, by raw or weak pointer (a shared_ptr to
/// the object holding the handler is a reference cycle). Asynchronous events (the
/// default) run each handler in a task of its own; synchronous ones are awaited.
class BaseObject {
 public:
  explicit BaseObject(std::string name);
  virtual ~BaseObject() = default;
  BaseObject(const BaseObject&) = delete;
  BaseObject& operator=(const BaseObject&) = delete;

  uint64_t id() const { return id_; }
  const std::string& name() const { return name_; }
  std::string to_string() const { return name_; }

  /// The task manager, set by `setup()`. Throws if not set up yet.
  TaskManager& task_manager() const;
  bool has_task_manager() const { return task_manager_ != nullptr; }

  /// Wires the object up with a task manager. Owners call it on their children.
  virtual Awaitable<void> setup(TaskManager& task_manager);
  /// Waits for running event handlers to finish, except the one calling it (if any).
  virtual Awaitable<void> cleanup();

  /// Creates a task named "<this>::<name>" on the task manager.
  Task create_task(Awaitable<void> coro, const std::string& name = "task");
  Awaitable<void> cancel_task(Task task, std::optional<Seconds> timeout = Seconds(1.0));

  /// Adds a handler for `event`. Returns an id for `remove_event_handler`.
  template <typename F>
  uint64_t add_event_handler(const std::string& event, F handler) {
    using traits = detail::handler_traits<F>;
    typename traits::function fn;
    if constexpr (std::is_void_v<typename traits::result>) {
      fn = [h = std::move(handler)](auto... args) -> Awaitable<void> {
        h(std::move(args)...);
        co_return;
      };
    } else {
      fn = std::move(handler);
    }
    auto it = events_.find(event);
    if (it == events_.end()) {
      logger::warning("{}: event handler {} not registered", name_, event);
      return 0;
    }
    auto id = ++next_handler_id_;
    it->second.handlers.push_back({id, std::any(std::move(fn))});
    return id;
  }

  void remove_event_handler(const std::string& event, uint64_t handler_id);
  bool has_event_handlers(const std::string& event) const;

 protected:
  void register_event_handler(const std::string& event, bool sync = false);

  /// Fires `event`. The argument types must match the handlers' parameters.
  template <typename... Args>
  Awaitable<void> call_event_handler(const std::string& event, Args... args) {
    auto it = events_.find(event);
    if (it == events_.end() || it->second.handlers.empty()) co_return;
    using Fn = std::function<Awaitable<void>(Args...)>;
    // Copy: a handler may add or remove handlers while running.
    auto handlers = it->second.handlers;
    bool sync = it->second.sync;
    for (auto& h : handlers) {
      auto* fn = std::any_cast<Fn>(&h.fn);
      if (!fn) {
        logger::error("{}: handler for event '{}' has the wrong signature", name_, event);
        continue;
      }
      if (sync) {
        std::exception_ptr error;
        try {
          co_await (*fn)(args...);
        } catch (...) {
          error = std::current_exception();
        }
        if (error) handle_event_exception(event, error);
      } else {
        // The coroutine refers to the callable that created it, so the task
        // keeps its own copy alive.
        auto run = [](Fn f, Args... a) -> Awaitable<void> { co_await f(std::move(a)...); };
        spawn_event_task(co_await asio::this_coro::executor, event, run(*fn, args...));
      }
    }
  }

 private:
  struct Handler {
    uint64_t id;
    std::any fn;
  };
  struct EventInfo {
    bool sync = false;
    std::vector<Handler> handlers;
  };
  // Shared with the handler tasks, which may outlive the object.
  struct EventTasks {
    struct Running {
      std::string event;
      Executor strand;  ///< The task's own strand: how cleanup() recognizes its caller.
    };
    std::map<uint64_t, Running> running;
    uint64_t next_id = 0;
    Condition changed;
  };

  void handle_event_exception(const std::string& event, const std::exception_ptr& e);
  void spawn_event_task(Executor ex, const std::string& event, Awaitable<void> coro);

  uint64_t id_;
  std::string name_;
  TaskManager* task_manager_ = nullptr;
  std::map<std::string, EventInfo> events_;
  uint64_t next_handler_id_ = 0;
  std::shared_ptr<EventTasks> event_tasks_ = std::make_shared<EventTasks>();
};

}  // namespace pipecat
