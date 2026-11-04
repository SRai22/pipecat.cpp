#include <boost/test/unit_test.hpp>

#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/asyncio.hpp"

using namespace pipecat;

BOOST_AUTO_TEST_SUITE(asyncio)

BOOST_AUTO_TEST_CASE(queue_get_waits_for_put) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    Queue<int> q;
    int got = 0;
    // A coroutine lambda reads its captures from the closure, so the closure
    // must outlive the task; a temporary would dangle.
    auto getter = [&]() -> Awaitable<void> { got = co_await q.get(); };
    auto t = tm.create_task(getter(), "getter");
    co_await sleep(Seconds(0.01));
    BOOST_TEST(got == 0);
    q.put_nowait(42);
    co_await wait_task(t);
    BOOST_TEST(got == 42);
  }());
}

BOOST_AUTO_TEST_CASE(cancel_task_interrupts_wait) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    Event never;
    bool reached_end = false;
    auto waiter = [&]() -> Awaitable<void> {
      co_await never.wait();
      reached_end = true;
    };
    auto t = tm.create_task(waiter(), "waiter");
    co_await sleep(Seconds(0.01));
    co_await tm.cancel_task(t);
    BOOST_TEST(t->done);
    BOOST_TEST(t->cancelled());
    BOOST_TEST(!reached_end);
    BOOST_TEST(tm.current_tasks().empty());
  }());
}

BOOST_AUTO_TEST_CASE(cancel_before_start) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    bool ran_past_sleep = false;
    auto sleeper = [&]() -> Awaitable<void> {
      co_await sleep(Seconds(10));
      ran_past_sleep = true;
    };
    auto t = tm.create_task(sleeper(), "sleeper");
    co_await tm.cancel_task(t);
    BOOST_TEST(t->done);
    BOOST_TEST(!ran_past_sleep);
  }());
}

BOOST_AUTO_TEST_CASE(wait_for_times_out) {
  run_sync([]() -> Awaitable<void> {
    Event never;
    bool timed_out = false;
    try {
      co_await wait_for(never.wait(), Seconds(0.02));
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    BOOST_TEST(timed_out);
    Event set;
    set.set();
    co_await wait_for(set.wait(), Seconds(1));
  }());
}

BOOST_AUTO_TEST_CASE(event_wakes_waiter_even_if_cleared) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    Event ev;
    bool woke = false;
    auto waiter = [&]() -> Awaitable<void> {
      co_await ev.wait();
      woke = true;
    };
    auto t = tm.create_task(waiter(), "w");
    co_await sleep(Seconds(0.005));
    ev.set();
    ev.clear();
    co_await wait_task(t);
    BOOST_TEST(woke);
  }());
}

BOOST_AUTO_TEST_CASE(to_thread_returns_value) {
  run_sync([]() -> Awaitable<void> {
    int v = co_await to_thread([] { return 7; });
    BOOST_TEST(v == 7);
  }());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(asyncio_wait_for)

BOOST_AUTO_TEST_CASE(failing_operation_reports_its_error_at_once) {
  run_sync([]() -> Awaitable<void> {
    auto failing = []() -> Awaitable<void> {
      co_await sleep(Seconds(0.01));
      throw std::runtime_error("boom");
    };
    auto start = std::chrono::steady_clock::now();
    std::string what;
    try {
      co_await wait_for(failing(), Seconds(2));
    } catch (const TimeoutError&) {
      what = "timeout";
    } catch (const std::runtime_error& e) {
      what = e.what();
    }
    BOOST_TEST(what == "boom");
    BOOST_TEST((std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500)));
  }());
}

BOOST_AUTO_TEST_CASE(value_is_returned) {
  run_sync([]() -> Awaitable<void> {
    Queue<int> q;
    q.put_nowait(5);
    int v = co_await wait_for(q.get(), Seconds(1));
    BOOST_TEST(v == 5);
  }());
}

BOOST_AUTO_TEST_SUITE_END()
