// Asyncio-style primitives on top of Boost.Asio C++20 coroutines.
//
// Pipecat objects run on a single-threaded io_context, the way the Python
// framework runs on one asyncio loop, so none of these primitives lock. Every
// wait is cancellable: cancelling a task (see TaskManager) makes the wait it is
// suspended in throw `boost::system::system_error` with `operation_aborted`.
#pragma once

#include <boost/asio.hpp>
#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/experimental/parallel_group.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace asio = boost::asio;
using error_code = boost::system::error_code;

template <typename T = void>
using Awaitable = asio::awaitable<T>;
using Executor = asio::any_io_executor;
using Seconds = std::chrono::duration<double>;

/// Raised by `wait_for()` when the operation does not finish in time.
class TimeoutError : public std::runtime_error {
 public:
  TimeoutError() : std::runtime_error("timeout") {}
};

/// Whether `e` is the error a cancelled wait throws.
bool is_cancellation(const std::exception_ptr& e);

/// The message of an exception, or "unknown exception".
std::string exception_message(const std::exception_ptr& e);

namespace detail {

struct ConditionState : std::enable_shared_from_this<ConditionState> {
  struct Waiter {
    uint64_t id;
    asio::any_completion_handler<void(error_code)> handler;
    asio::cancellation_slot slot;
    asio::any_io_executor executor;
  };
  std::list<Waiter> waiters;
  uint64_t next_id = 0;

  void complete(std::list<Waiter>::iterator it, error_code ec, bool from_slot);
  void cancel(uint64_t id);
};

}  // namespace detail

/// Wakes coroutines waiting on it. Notifications are not remembered: only
/// coroutines already waiting are woken.
class Condition {
 public:
  Condition();
  ~Condition();
  Condition(const Condition&) = delete;
  Condition& operator=(const Condition&) = delete;

  void notify_all();
  void notify_one();
  bool has_waiters() const { return !state_->waiters.empty(); }

  template <typename Token>
  auto async_wait(Token&& token) {
    return asio::async_initiate<Token, void(error_code)>(
        [st = state_](auto handler) {
          auto slot = asio::get_associated_cancellation_slot(handler);
          auto id = ++st->next_id;
          asio::any_io_executor ex = asio::get_associated_executor(handler, asio::system_executor());
          st->waiters.push_back({id, std::move(handler), slot, std::move(ex)});
          if (slot.is_connected()) {
            slot.assign([w = std::weak_ptr<detail::ConditionState>(st), id](asio::cancellation_type) {
              if (auto s = w.lock()) s->cancel(id);
            });
          }
        },
        token);
  }

  Awaitable<void> wait();

 private:
  std::shared_ptr<detail::ConditionState> state_;
};

/// asyncio.Event: a flag coroutines can wait to be set.
class Event {
 public:
  void set();
  void clear() { flag_ = false; }
  bool is_set() const { return flag_; }
  /// Returns once the flag is set. A waiter woken by `set()` returns even if
  /// the flag was cleared again before it resumed, as in asyncio.
  Awaitable<void> wait();

 private:
  bool flag_ = false;
  Condition cond_;
};

/// asyncio.Queue (unbounded).
template <typename T>
class Queue {
 public:
  void put_nowait(T item) {
    items_.push_back(std::move(item));
    cond_.notify_one();
  }
  Awaitable<void> put(T item) {
    put_nowait(std::move(item));
    co_return;
  }
  Awaitable<T> get() {
    while (items_.empty()) co_await cond_.wait();
    T item = std::move(items_.front());
    items_.pop_front();
    co_return item;
  }
  std::optional<T> get_nowait() {
    if (items_.empty()) return std::nullopt;
    T item = std::move(items_.front());
    items_.pop_front();
    return item;
  }
  bool empty() const { return items_.empty(); }
  size_t size() const { return items_.size(); }
  void clear() { items_.clear(); }
  std::deque<T>& items() { return items_; }

 private:
  std::deque<T> items_;
  Condition cond_;
};

/// Suspends the calling coroutine for `duration`.
Awaitable<void> sleep(Seconds duration);

/// Runs `op`, throwing TimeoutError if it takes longer than `timeout`. The
/// operation is cancelled on timeout.
template <typename T>
Awaitable<T> wait_for(Awaitable<T> op, Seconds timeout) {
  auto ex = co_await asio::this_coro::executor;
  asio::steady_timer timer(ex);
  timer.expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout));
  // wait_for_one (not the `||` operator, which waits for a success) so a
  // failing operation reports its own error right away.
  auto group = asio::experimental::make_parallel_group(asio::co_spawn(ex, std::move(op), asio::deferred),
                                                       timer.async_wait(asio::deferred));
  if constexpr (std::is_void_v<T>) {
    auto [order, op_error, timer_ec] =
        co_await group.async_wait(asio::experimental::wait_for_one(), asio::use_awaitable);
    if (!op_error) co_return;  // Finished, even if the timer fired in the same instant.
    if (order[0] == 0 || timer_ec) std::rethrow_exception(op_error);
    throw TimeoutError();
  } else {
    auto [order, op_error, value, timer_ec] =
        co_await group.async_wait(asio::experimental::wait_for_one(), asio::use_awaitable);
    // A result produced as the timer fired is kept, not dropped.
    if (!op_error) co_return std::move(value);
    if (order[0] == 0 || timer_ec) std::rethrow_exception(op_error);
    throw TimeoutError();
  }
}

/// A spawned coroutine, the counterpart of asyncio.Task.
struct TaskState {
  std::string name;
  asio::cancellation_signal signal;
  bool done = false;
  bool cancel_requested = false;
  std::exception_ptr exception;
  Event done_event;

  bool cancelled() const { return done && (cancel_requested || is_cancellation(exception)); }
};
using Task = std::shared_ptr<TaskState>;

/// Waits for `task` to finish. Never throws the task's own exception.
Awaitable<void> wait_task(const Task& task);

/// Requests cancellation of `task` without waiting for it to finish.
void request_cancel(const Task& task);

/// Creates and tracks the tasks of a pipeline, so they can be cancelled and
/// reported at teardown.
class TaskManager {
 public:
  explicit TaskManager(Executor executor);

  Executor executor() const { return executor_; }

  /// Starts `coro` as a task. Exceptions other than cancellation are logged.
  Task create_task(Awaitable<void> coro, std::string name);

  /// Requests cancellation and waits for the task to finish, at most `timeout`.
  Awaitable<void> cancel_task(Task task, std::optional<Seconds> timeout = Seconds(1.0));

  /// Tasks still running.
  std::vector<Task> current_tasks() const;

 private:
  Executor executor_;
  std::list<Task> tasks_;
};

/// Runs `fn` on a background thread and resumes the caller on its executor
/// with the result. For blocking calls that must not stall the loop.
template <typename F>
Awaitable<std::invoke_result_t<F>> to_thread(F fn);

namespace detail {
asio::thread_pool& blocking_pool();
}

template <typename F>
Awaitable<std::invoke_result_t<F>> to_thread(F fn) {
  using R = std::invoke_result_t<F>;
  if constexpr (std::is_void_v<R>) {
    co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::exception_ptr)>(
        [&fn](auto handler) {
          asio::post(detail::blocking_pool(), [fn = std::move(fn), h = std::move(handler)]() mutable {
            std::exception_ptr error;
            try {
              fn();
            } catch (...) {
              error = std::current_exception();
            }
            auto ex = asio::get_associated_executor(h);
            asio::post(ex, [h = std::move(h), error]() mutable { std::move(h)(error); });
          });
        },
        asio::use_awaitable);
  } else {
    co_return co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::exception_ptr, R)>(
        [&fn](auto handler) {
          asio::post(detail::blocking_pool(), [fn = std::move(fn), h = std::move(handler)]() mutable {
            std::exception_ptr error;
            R result{};
            try {
              result = fn();
            } catch (...) {
              error = std::current_exception();
            }
            auto ex = asio::get_associated_executor(h);
            asio::post(ex, [h = std::move(h), error, r = std::move(result)]() mutable {
              std::move(h)(error, std::move(r));
            });
          });
        },
        asio::use_awaitable);
  }
}

}  // namespace pipecat
