#include <boost/test/unit_test.hpp>

#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/base_object.hpp"

using namespace pipecat;

namespace {

class EventSource : public BaseObject {
 public:
  EventSource() : BaseObject("EventSource") { register_event_handler("on_ping"); }
  Awaitable<void> ping() { co_await call_event_handler("on_ping"); }
};

}  // namespace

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

BOOST_AUTO_TEST_SUITE(event_handler_tasks)

BOOST_AUTO_TEST_CASE(a_handler_that_calls_cleanup_does_not_wait_for_itself) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    EventSource source;
    co_await source.setup(tm);
    bool finished = false;
    source.add_event_handler("on_ping", [&]() -> Awaitable<void> {
      co_await wait_for(source.cleanup(), Seconds(2));  // nested coroutine, as a real handler would
      finished = true;
    });
    co_await source.ping();
    BOOST_TEST(co_await wait_until([&] { return finished; }, 1.0));
    co_await source.cleanup();
  }());
}

BOOST_AUTO_TEST_CASE(cleanup_still_waits_for_the_other_handlers) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    EventSource source;
    co_await source.setup(tm);
    Event release;
    bool finished = false;
    source.add_event_handler("on_ping", [&]() -> Awaitable<void> {
      co_await release.wait();
      finished = true;
    });
    co_await source.ping();
    auto releaser = [&]() -> Awaitable<void> {
      co_await sleep(Seconds(0.05));
      release.set();
    };
    tm.create_task(releaser(), "releaser");
    co_await source.cleanup();
    BOOST_TEST(finished);
  }());
}

BOOST_AUTO_TEST_CASE(a_handler_may_outlive_the_object_that_fired_it) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    auto finished = std::make_shared<bool>(false);
    {
      auto source = std::make_unique<EventSource>();
      co_await source->setup(tm);
      source->add_event_handler("on_ping", [finished]() -> Awaitable<void> {
        co_await sleep(Seconds(0.02));
        *finished = true;
      });
      co_await source->ping();
    }
    BOOST_TEST(co_await wait_until([&] { return *finished; }, 1.0));
  }());
}

BOOST_AUTO_TEST_SUITE_END()
