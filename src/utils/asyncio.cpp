#include "pipecat/utils/asyncio.hpp"

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

bool is_cancellation(const std::exception_ptr& e) {
  if (!e) return false;
  try {
    std::rethrow_exception(e);
  } catch (const boost::system::system_error& se) {
    return se.code() == asio::error::operation_aborted;
  } catch (const asio::multiple_exceptions& me) {
    return is_cancellation(me.first_exception());
  } catch (...) {
    return false;
  }
}

std::string exception_message(const std::exception_ptr& e) {
  if (!e) return {};
  try {
    std::rethrow_exception(e);
  } catch (const asio::multiple_exceptions& me) {
    return exception_message(me.first_exception());
  } catch (const std::exception& ex) {
    return ex.what();
  } catch (...) {
    return "unknown exception";
  }
}

namespace detail {

void ConditionState::complete(std::list<Waiter>::iterator it, error_code ec, bool from_slot) {
  auto handler = std::move(it->handler);
  auto ex = std::move(it->executor);
  // Clearing the slot from inside its own handler would destroy the running handler.
  if (!from_slot && it->slot.is_connected()) it->slot.clear();
  waiters.erase(it);
  asio::post(ex, [h = std::move(handler), ec]() mutable { std::move(h)(ec); });
}

void ConditionState::cancel(uint64_t id) {
  for (auto it = waiters.begin(); it != waiters.end(); ++it) {
    if (it->id == id) {
      complete(it, asio::error::operation_aborted, true);
      return;
    }
  }
}

asio::thread_pool& blocking_pool() {
  static asio::thread_pool pool(4);
  return pool;
}

}  // namespace detail

Condition::Condition() : state_(std::make_shared<detail::ConditionState>()) {}

Condition::~Condition() {
  while (!state_->waiters.empty()) state_->complete(state_->waiters.begin(), asio::error::operation_aborted, false);
}

void Condition::notify_all() {
  while (!state_->waiters.empty()) state_->complete(state_->waiters.begin(), {}, false);
}

void Condition::notify_one() {
  if (!state_->waiters.empty()) state_->complete(state_->waiters.begin(), {}, false);
}

Awaitable<void> Condition::wait() { co_await async_wait(asio::use_awaitable); }

void Event::set() {
  flag_ = true;
  cond_.notify_all();
}

Awaitable<void> Event::wait() {
  if (!flag_) co_await cond_.wait();
}

Awaitable<void> sleep(Seconds duration) {
  asio::steady_timer timer(co_await asio::this_coro::executor);
  timer.expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(duration));
  co_await timer.async_wait(asio::use_awaitable);
}

Awaitable<void> wait_task(const Task& task) {
  if (!task) co_return;
  while (!task->done) co_await task->done_event.wait();
}

void request_cancel(const Task& task) {
  if (task && !task->done) {
    task->cancel_requested = true;
    task->signal.emit(asio::cancellation_type::terminal);
  }
}

TaskManager::TaskManager(Executor executor) : executor_(std::move(executor)) {}

Task TaskManager::create_task(Awaitable<void> coro, std::string name) {
  auto task = std::make_shared<TaskState>();
  task->name = std::move(name);
  tasks_.push_back(task);
  auto it = std::prev(tasks_.end());
  asio::co_spawn(executor_, std::move(coro),
                 asio::bind_cancellation_slot(task->signal.slot(), [this, task, it](std::exception_ptr e) {
                   task->done = true;
                   task->exception = e;
                   if (e && !is_cancellation(e)) {
                     logger::error("{}: unexpected exception: {}", task->name, exception_message(e));
                   }
                   tasks_.erase(it);
                   task->done_event.set();
                 }));
  logger::trace("{}: task created", task->name);
  return task;
}

Awaitable<void> TaskManager::cancel_task(Task task, std::optional<Seconds> timeout) {
  if (!task || task->done) co_return;
  task->cancel_requested = true;
  task->signal.emit(asio::cancellation_type::terminal);
  try {
    if (timeout) {
      co_await wait_for(wait_task(task), *timeout);
    } else {
      co_await wait_task(task);
    }
  } catch (const TimeoutError&) {
    logger::warning("{}: timed out waiting for task to finish", task->name);
  }
}

std::vector<Task> TaskManager::current_tasks() const { return {tasks_.begin(), tasks_.end()}; }

}  // namespace pipecat
