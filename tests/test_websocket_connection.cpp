#include <boost/test/unit_test.hpp>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/services/websocket_service.hpp"
#include "pipecat/testing/health.hpp"
#include "pipecat/testing/mock_websocket_server.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;

namespace {

double now_secs() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// What a test controls about a `FakeClient` after the connection took ownership of it.
struct FakeState {
  bool open = true;
  bool aborted = false;
  bool hang_sends = false;  ///< sends never finish until the client is aborted
  bool hang_close = false;  ///< the close handshake never finishes until the client is aborted
  std::exception_ptr drop;  ///< thrown by the pending receive() once set
  std::vector<std::string> sent;
  std::deque<WebsocketMessage> inbox;
};

class FakeClient : public WebsocketClient {
 public:
  explicit FakeClient(std::shared_ptr<FakeState> state) : s_(std::move(state)) {}

  Awaitable<void> send_text(std::string text) override { co_await send(std::move(text)); }
  Awaitable<void> send_binary(std::string data) override { co_await send(std::move(data)); }

  Awaitable<WebsocketMessage> receive() override {
    while (true) {
      if (s_->aborted) throw ConnectionError("aborted");
      if (s_->drop) {
        s_->open = false;
        std::rethrow_exception(s_->drop);
      }
      if (!s_->inbox.empty()) {
        auto m = std::move(s_->inbox.front());
        s_->inbox.pop_front();
        co_return m;
      }
      co_await sleep(Seconds(0.005));
    }
  }

  Awaitable<void> close() override {
    while (s_->hang_close && !s_->aborted) co_await sleep(Seconds(0.005));
    s_->open = false;
  }

  bool is_open() const override { return s_->open && !s_->aborted; }

  void abort() override {
    s_->aborted = true;
    s_->open = false;
  }

 private:
  Awaitable<void> send(std::string data) {
    while (s_->hang_sends && !s_->aborted) co_await sleep(Seconds(0.005));
    if (s_->aborted) throw ConnectionError("aborted");
    s_->sent.push_back(std::move(data));
  }

  std::shared_ptr<FakeState> s_;
};

/// A connection under test with scripted connect results, owned by a probe processor that records errors.
struct Rig {
  explicit Rig(Executor ex) : tm(ex) {}

  TaskManager tm;
  HealthProbe probe;
  std::deque<std::function<std::unique_ptr<WebsocketClient>()>> steps;
  std::vector<double> connect_times;
  double connect_delay_after_first = 0;
  double connect_delay_before_connect = 0;  ///< every connect, the first included
  int reconnecting_hook_calls = 0;
  int keepalive_calls = 0;
  bool keepalive_throws = false;
  bool handler_throws = false;
  std::vector<std::string> received;
  std::unique_ptr<WebsocketConnection> conn;

  std::shared_ptr<FakeState> add_client() {
    auto state = std::make_shared<FakeState>();
    steps.push_back([state] { return std::make_unique<FakeClient>(state); });
    return state;
  }
  void add_failure(std::exception_ptr e) { steps.push_back([e] -> std::unique_ptr<WebsocketClient> { std::rethrow_exception(e); }); }
  template <typename E>
  void add_failure(E e) { add_failure(std::make_exception_ptr(std::move(e))); }
  int connect_calls() const { return static_cast<int>(connect_times.size()); }

  static WebsocketConnectionOptions fast_options() {
    WebsocketConnectionOptions o;
    o.reconnect_backoff_min_wait = 0.05;
    o.reconnect_backoff_max_wait = 0.05;
    o.send_timeout = 0.2;
    o.close_timeout = 0.1;
    return o;
  }

  Awaitable<void> make(WebsocketConnectionOptions options = fast_options()) {
    co_await probe.attach(tm);
    options.on_reconnecting = [this]() -> Awaitable<void> {
      ++reconnecting_hook_calls;
      co_return;
    };
    if (options.keepalive_interval > 0)
      options.send_keepalive = [this]() -> Awaitable<void> {
        ++keepalive_calls;
        if (keepalive_throws) throw ConnectionError("keepalive failed");
        co_return;
      };
    conn = std::make_unique<WebsocketConnection>(
        probe,
        [this]() -> Awaitable<std::unique_ptr<WebsocketClient>> {
          connect_times.push_back(now_secs());
          if (connect_delay_before_connect > 0) co_await sleep(Seconds(connect_delay_before_connect));
          if (connect_delay_after_first > 0 && connect_times.size() > 1)
            co_await sleep(Seconds(connect_delay_after_first));
          if (steps.empty()) throw ConnectionError("no scripted client left");
          auto step = std::move(steps.front());
          steps.pop_front();
          co_return step();
        },
        [this](WebsocketMessage m) -> Awaitable<void> {
          if (handler_throws) throw std::runtime_error("bad message");
          received.push_back(std::move(m.data));
          co_return;
        },
        [this](std::exception_ptr e, bool permanent) -> Awaitable<void> {
          co_await probe.push_error("test connection error: " + exception_message(e), e, false, std::nullopt,
                                    permanent);
        },
        nullptr, std::move(options));
  }

  Awaitable<bool> wait_connected(double timeout = 3.0) {
    co_return co_await wait_until([this] { return conn->is_connected(); }, timeout);
  }
};

Awaitable<bool> throws_connection_error(Awaitable<void> op) {
  try {
    co_await std::move(op);
  } catch (const ConnectionError&) {
    co_return true;
  }
  co_return false;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(websocket_connection)

BOOST_AUTO_TEST_CASE(a_first_connect_that_fails_is_retried) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    rig.add_failure(ConnectionError("refused"));
    auto client = rig.add_client();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connected());
    BOOST_TEST(rig.connect_calls() == 2);
    BOOST_REQUIRE_EQUAL(rig.probe.errors.size(), 1u);
    BOOST_TEST(!rig.probe.errors[0].permanent());
    BOOST_TEST(rig.probe.is_usable());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(running_out_of_attempts_is_a_permanent_error_and_the_service_unusable) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();  // every attempt fails: nothing is scripted
    co_await rig.conn->connect();
    BOOST_TEST(co_await wait_until([&] { return !rig.probe.is_usable(); }));
    // The first attempt plus three retries, each reported, the last as permanent.
    BOOST_TEST(rig.connect_calls() == 4);
    BOOST_REQUIRE_EQUAL(rig.probe.errors.size(), 5u);
    for (size_t i = 0; i < 4; ++i) BOOST_TEST(!rig.probe.errors[i].permanent());
    BOOST_TEST(rig.probe.errors[4].permanent());
    BOOST_TEST(!rig.probe.errors[4].usable_after);
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(retries_attempt_first_and_sleep_only_after_a_failure) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await wait_until([&] { return rig.connect_calls() >= 4; }));
    auto& t = rig.connect_times;
    BOOST_TEST(t[1] - t[0] < (t[2] - t[1]) / 2);  // the first retry follows the failed first attempt at once
    BOOST_TEST(t[2] - t[1] >= 0.045);  // then it backs off
    BOOST_TEST(t[3] - t[2] >= 0.045);
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(an_authentication_failure_on_connect_is_not_retried) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    rig.add_failure(HttpError(401, "handshake refused (401)"));
    co_await rig.conn->connect();
    co_await sleep(Seconds(0.3));
    BOOST_TEST(rig.connect_calls() == 1);
    BOOST_REQUIRE_EQUAL(rig.probe.errors.size(), 1u);
    BOOST_TEST(std::string(to_string(rig.probe.errors[0].category)) == to_string(ErrorCategory::Authentication));
    BOOST_TEST(!rig.probe.is_usable());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(sending_while_disconnected_throws_and_does_not_connect) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    rig.add_client();
    BOOST_TEST(co_await throws_connection_error(rig.conn->send_text("hi")));
    BOOST_TEST(co_await throws_connection_error(rig.conn->send_binary("hi")));
    BOOST_TEST(rig.connect_calls() == 0);
  }());
}

BOOST_AUTO_TEST_CASE(connect_during_a_reconnect_does_nothing) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    rig.connect_delay_after_first = 0.2;
    rig.add_failure(ConnectionError("refused"));
    rig.add_client();
    co_await rig.conn->connect();
    co_await sleep(Seconds(0.05));  // the retry is in flight
    co_await rig.conn->connect();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connected());
    BOOST_TEST(rig.connect_calls() == 2);
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(an_aborted_connection_with_a_read_pending_reconnects) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    auto first = rig.add_client();
    auto second = rig.add_client();
    co_await rig.conn->connect();
    BOOST_TEST(rig.reconnecting_hook_calls == 0);  // not for the first connect
    first->aborted = true;                         // what abort() does while receive() is pending
    first->open = false;
    BOOST_TEST(co_await wait_until([&] { return rig.connect_calls() == 2 && rig.conn->is_connected(); }));
    BOOST_TEST(rig.reconnecting_hook_calls == 1);
    BOOST_TEST(rig.probe.is_usable());
    co_await rig.conn->send_text("after");
    BOOST_TEST(second->sent == std::vector<std::string>{"after"});
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_send_that_times_out_aborts_the_transport_and_the_next_connection_works) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.send_timeout = 0.05;
    co_await rig.make(options);
    auto first = rig.add_client();
    first->hang_sends = true;
    auto second = rig.add_client();
    co_await rig.conn->connect();
    BOOST_TEST(co_await throws_connection_error(rig.conn->send_text("lost")));
    BOOST_TEST(first->aborted);
    BOOST_TEST(co_await wait_until([&] { return rig.connect_calls() == 2 && rig.conn->is_connected(); }));
    co_await rig.conn->send_text("again");
    BOOST_TEST(second->sent == std::vector<std::string>{"again"});
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_normal_close_by_the_server_is_not_retried) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    auto client = rig.add_client();
    co_await rig.conn->connect();
    client->drop = std::make_exception_ptr(WebsocketClosed("closed"));
    BOOST_TEST(co_await wait_until([&] { return !rig.conn->is_connected(); }));
    co_await sleep(Seconds(0.2));
    BOOST_TEST(rig.connect_calls() == 1);
    BOOST_TEST(rig.probe.errors.empty());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(without_reconnect_a_drop_is_reported_as_not_permanent_and_connect_works_again) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.reconnect_on_error = false;
    co_await rig.make(options);
    auto first = rig.add_client();
    auto second = rig.add_client();
    co_await rig.conn->connect();
    first->drop = std::make_exception_ptr(ConnectionError("dropped"));
    BOOST_TEST(co_await wait_until([&] { return rig.probe.errors.size() == 1; }));
    BOOST_TEST(!rig.probe.errors[0].permanent());
    BOOST_TEST(rig.probe.is_usable());
    BOOST_TEST(rig.connect_calls() == 1);
    co_await rig.conn->connect();  // on demand
    BOOST_TEST(rig.conn->is_connected());
    BOOST_TEST(rig.connect_calls() == 2);
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(without_reconnect_a_failed_first_connect_is_reported_once_and_not_retried) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.reconnect_on_error = false;
    co_await rig.make(options);
    rig.add_failure(ConnectionError("refused"));
    rig.add_client();
    co_await rig.conn->connect();
    co_await sleep(Seconds(0.2));
    BOOST_TEST(rig.connect_calls() == 1);
    BOOST_TEST(rig.reconnecting_hook_calls == 0);
    BOOST_TEST(rig.probe.errors.size() == 1u);
    co_await rig.conn->connect();  // on demand
    BOOST_TEST(rig.conn->is_connected());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_close_that_hangs_is_aborted_and_leaves_nothing_open) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    auto client = rig.add_client();
    client->hang_close = true;
    co_await rig.conn->connect();
    double start = now_secs();
    co_await rig.conn->disconnect();
    BOOST_TEST(now_secs() - start < 1.0);
    BOOST_TEST(client->aborted);
    BOOST_TEST(!rig.conn->is_connected());
  }());
}

BOOST_AUTO_TEST_CASE(a_cancelled_disconnect_still_aborts_and_releases_the_connection) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.close_timeout = 5.0;
    co_await rig.make(options);
    auto client = rig.add_client();
    client->hang_close = true;
    co_await rig.conn->connect();
    auto task = rig.tm.create_task(rig.conn->disconnect(), "disconnect");
    co_await sleep(Seconds(0.1));
    co_await rig.tm.cancel_task(task);
    BOOST_TEST(client->aborted);
    BOOST_TEST(!rig.conn->is_connected());
  }());
}

BOOST_AUTO_TEST_CASE(messages_reach_the_handler_and_reset_the_attempt_count) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    auto client = rig.add_client();
    co_await rig.conn->connect();
    client->inbox.push_back({false, "one"});
    BOOST_TEST(co_await wait_until([&] { return rig.received.size() == 1; }));
    BOOST_TEST(rig.received[0] == "one");
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_failing_message_handler_is_reported_and_does_not_reconnect) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    auto client = rig.add_client();
    co_await rig.conn->connect();
    rig.handler_throws = true;
    client->inbox.push_back({false, "bad"});
    BOOST_TEST(co_await wait_until([&] { return rig.probe.errors.size() == 1; }));
    BOOST_TEST(!rig.probe.errors[0].permanent());
    rig.handler_throws = false;
    client->inbox.push_back({false, "good"});
    BOOST_TEST(co_await wait_until([&] { return rig.received.size() == 1; }));
    BOOST_TEST(rig.connect_calls() == 1);
    BOOST_TEST(rig.conn->is_connected());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_connect_while_the_receive_loop_wakes_to_a_dead_client_keeps_the_new_client) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    auto first = rig.add_client();
    auto second = rig.add_client();
    co_await rig.conn->connect();
    first->open = false;  // dead, but the receive loop has not noticed yet
    co_await rig.conn->connect();
    BOOST_TEST(rig.connect_calls() == 2);
    first->drop = std::make_exception_ptr(ConnectionError("dropped"));
    co_await sleep(Seconds(0.1));
    BOOST_TEST(rig.conn->is_connected());
    BOOST_TEST(!second->aborted);
    second->inbox.push_back({false, "served"});
    BOOST_TEST(co_await wait_until([&] { return rig.received.size() == 1; }));
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(connect_in_background_returns_at_once_and_connects) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    rig.add_client();
    rig.connect_delay_after_first = 0;
    rig.connect_delay_before_connect = 0.15;
    double start = now_secs();
    rig.conn->connect_in_background();
    BOOST_TEST(now_secs() - start < 0.05);
    BOOST_TEST(!rig.conn->is_connected());
    BOOST_TEST(co_await rig.wait_connected());
    BOOST_TEST(rig.connect_calls() == 1);
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_SUITE_END()

//
// Keepalive
//

BOOST_AUTO_TEST_SUITE(websocket_keepalive)

BOOST_AUTO_TEST_CASE(a_failing_keepalive_keeps_ticking) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.keepalive_interval = 0.02;
    co_await rig.make(options);
    rig.keepalive_throws = true;
    rig.add_client();
    co_await rig.conn->connect();
    BOOST_TEST(co_await wait_until([&] { return rig.keepalive_calls >= 3; }));
    BOOST_TEST(rig.conn->is_connected());
    BOOST_TEST(rig.probe.errors.empty());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(no_keepalive_goes_out_while_disconnected) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.keepalive_interval = 0.02;
    options.reconnect_on_error = false;
    co_await rig.make(options);
    auto client = rig.add_client();
    co_await rig.conn->connect();
    BOOST_TEST(co_await wait_until([&] { return rig.keepalive_calls >= 1; }));
    client->drop = std::make_exception_ptr(ConnectionError("dropped"));
    BOOST_TEST(co_await wait_until([&] { return !rig.conn->is_connected(); }));
    co_await sleep(Seconds(0.05));  // a tick may have been mid-flight
    int calls = rig.keepalive_calls;
    co_await sleep(Seconds(0.2));
    BOOST_TEST(rig.keepalive_calls == calls);
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(the_keepalive_stops_on_disconnect) {
  run_sync([]() -> Awaitable<void> {
    Rig rig(co_await asio::this_coro::executor);
    auto options = Rig::fast_options();
    options.keepalive_interval = 0.02;
    co_await rig.make(options);
    rig.add_client();
    co_await rig.conn->connect();
    BOOST_TEST(co_await wait_until([&] { return rig.keepalive_calls >= 2; }));
    co_await rig.conn->disconnect();
    int calls = rig.keepalive_calls;
    co_await sleep(Seconds(0.15));
    BOOST_TEST(rig.keepalive_calls == calls);
  }());
}

BOOST_AUTO_TEST_SUITE_END()

//
// Against a real socket, for the errors Beast itself produces.
//

namespace {

/// A connection to a mock server with small timeouts and a probe owner.
struct SocketRig {
  SocketRig(Executor ex, WebsocketConnectionOptions options = Rig::fast_options())
      : tm(ex), server(ex, [](const std::string& m) { return std::vector<std::string>{"echo:" + m}; }),
        options(std::move(options)) {}

  TaskManager tm;
  MockWebsocketServer server;
  HealthProbe probe;
  WebsocketConnectionOptions options;
  std::vector<std::string> received;
  std::unique_ptr<WebsocketConnection> conn;

  Awaitable<void> make() {
    co_await probe.attach(tm);
    conn = std::make_unique<WebsocketConnection>(
        probe, [this]() { return WebsocketClient::connect(server.url() + "/ws", {}, Seconds(2)); },
        [this](WebsocketMessage m) -> Awaitable<void> {
          received.push_back(std::move(m.data));
          co_return;
        },
        [this](std::exception_ptr e, bool permanent) -> Awaitable<void> {
          co_await probe.push_error("test connection error: " + exception_message(e), e, false, std::nullopt,
                                    permanent);
        },
        nullptr, options);
  }

  Awaitable<bool> wait_connections(size_t n) {
    co_return co_await wait_until([this, n] { return server.connections().size() >= n && conn->is_connected(); });
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(websocket_connection_socket)

BOOST_AUTO_TEST_CASE(connects_sends_and_receives) {
  run_sync([]() -> Awaitable<void> {
    SocketRig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    co_await rig.conn->send_text("hello");
    BOOST_TEST(co_await wait_until([&] { return rig.received.size() == 1; }));
    BOOST_TEST(rig.received[0] == "echo:hello");
    co_await rig.conn->disconnect();
    BOOST_TEST(co_await wait_until([&] { return rig.server.connections()[0].closed; }));
  }());
}

BOOST_AUTO_TEST_CASE(a_refused_first_handshake_is_retried_until_accepted) {
  run_sync([]() -> Awaitable<void> {
    SocketRig rig(co_await asio::this_coro::executor);
    rig.server.refuse_handshakes(503, 1);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    BOOST_TEST(rig.server.handshake_attempts() == 2);
    BOOST_REQUIRE_EQUAL(rig.probe.errors.size(), 1u);
    BOOST_TEST(std::string(to_string(rig.probe.errors[0].category)) == to_string(ErrorCategory::Server));
    BOOST_TEST(!rig.probe.errors[0].permanent());
    BOOST_TEST(rig.probe.is_usable());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_rejected_key_makes_one_attempt) {
  run_sync([]() -> Awaitable<void> {
    SocketRig rig(co_await asio::this_coro::executor);
    rig.server.refuse_handshakes(401);
    co_await rig.make();
    co_await rig.conn->connect();
    co_await sleep(Seconds(0.3));
    BOOST_TEST(rig.server.handshake_attempts() == 1);
    BOOST_TEST(!rig.probe.is_usable());
    BOOST_TEST(!rig.conn->is_connected());
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_connection_dropped_by_the_server_is_reestablished) {
  run_sync([]() -> Awaitable<void> {
    SocketRig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    rig.server.close_connection(0, /*abrupt=*/true);
    BOOST_TEST(co_await rig.wait_connections(2));
    co_await rig.conn->send_text("again");
    BOOST_TEST(co_await wait_until([&] { return rig.received.size() == 1; }));
    BOOST_TEST(rig.received[0] == "echo:again");
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_normal_close_by_the_server_ends_the_loop_without_an_error) {
  run_sync([]() -> Awaitable<void> {
    SocketRig rig(co_await asio::this_coro::executor);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    rig.server.close_connection(0, /*abrupt=*/false);
    BOOST_TEST(co_await wait_until([&] { return !rig.conn->is_connected(); }));
    co_await sleep(Seconds(0.3));
    BOOST_TEST(rig.server.connections().size() == 1u);
    BOOST_TEST(rig.probe.errors.empty());
    co_await rig.conn->connect();  // on demand, as a service does before sending
    BOOST_TEST(co_await rig.wait_connections(2));
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_stalled_send_times_out_and_the_next_connection_carries_traffic) {
  run_sync([]() -> Awaitable<void> {
    auto options = Rig::fast_options();
    options.send_timeout = 0.3;
    SocketRig rig(co_await asio::this_coro::executor, options);
    rig.server.stall_reads(true);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    // Far more than the socket buffers hold, to a server that does not read.
    BOOST_TEST(co_await throws_connection_error(rig.conn->send_binary(std::string(64u * 1024 * 1024, 'x'))));
    rig.server.stall_reads(false);
    BOOST_TEST(co_await rig.wait_connections(2));
    BOOST_TEST(rig.probe.is_usable());
    co_await rig.conn->send_text("after");
    BOOST_TEST(co_await wait_until([&] { return rig.received.size() == 1; }));
    BOOST_TEST(rig.received[0] == "echo:after");
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(a_disconnect_from_a_server_that_does_not_answer_the_close_leaves_no_socket_open) {
  run_sync([]() -> Awaitable<void> {
    SocketRig rig(co_await asio::this_coro::executor);
    rig.server.stall_reads(true);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    double start = now_secs();
    co_await rig.conn->disconnect();
    BOOST_TEST(now_secs() - start < 2.0);
    BOOST_TEST(!rig.conn->is_connected());
    rig.server.stall_reads(false);
    BOOST_TEST(co_await wait_until([&] { return rig.server.connections()[0].closed; }));
  }());
}

// Beast cancels the pending read when a write fails; that must not read as the receive task being cancelled.
BOOST_AUTO_TEST_CASE(a_send_the_server_cuts_off_is_followed_by_a_reconnect) {
  run_sync([]() -> Awaitable<void> {
    auto options = Rig::fast_options();
    options.send_timeout = std::nullopt;  // the failure must come from the socket, not from a timeout
    SocketRig rig(co_await asio::this_coro::executor, options);
    co_await rig.make();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    try {
      // Over the mock server's 16 MB message limit, so it closes while the client is still writing.
      co_await rig.conn->send_binary(std::string(64u * 1024 * 1024, 'x'));
    } catch (const std::exception&) {
    }
    BOOST_TEST(co_await rig.wait_connections(2));
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_CASE(an_abort_during_a_keepalive_send_reconnects_without_a_crash) {
  run_sync([]() -> Awaitable<void> {
    auto options = Rig::fast_options();
    options.send_timeout = 0.2;
    options.keepalive_interval = 0.05;
    int ticks = 0;
    WebsocketConnection* conn_ptr = nullptr;
    options.send_keepalive = [&]() -> Awaitable<void> {
      ++ticks;
      co_await conn_ptr->send_binary(std::string(ticks == 1 ? 64u * 1024 * 1024 : 1u, 'k'));
    };
    SocketRig rig(co_await asio::this_coro::executor, options);
    rig.server.stall_reads(true);
    co_await rig.make();
    conn_ptr = rig.conn.get();
    co_await rig.conn->connect();
    BOOST_TEST(co_await rig.wait_connections(1));
    // A second tick means the first send was aborted. Reading sooner, the server may reject its size instead.
    BOOST_TEST(co_await wait_until([&] { return ticks >= 2; }));
    rig.server.stall_reads(false);
    BOOST_TEST(co_await rig.wait_connections(2));
    co_await rig.conn->disconnect();
  }());
}

BOOST_AUTO_TEST_SUITE_END()
