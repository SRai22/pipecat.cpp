#include "pipecat/services/websocket_service.hpp"

#include <algorithm>
#include <cmath>

#include "pipecat/utils/errors.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
/// Sets a flag for the scope, including when the coroutine is cancelled.
struct FlagGuard {
  bool& flag;
  explicit FlagGuard(bool& f) : flag(f) { flag = true; }
  ~FlagGuard() { flag = false; }
};
}  // namespace

WebsocketConnection::WebsocketConnection(FrameProcessor& owner, ConnectFn connect, MessageFn on_message,
                                         ErrorFn on_error, ConnectedFn on_connected,
                                         WebsocketConnectionOptions options)
    : owner_(owner),
      connect_fn_(std::move(connect)),
      on_message_(std::move(on_message)),
      on_error_(std::move(on_error)),
      on_connected_(std::move(on_connected)),
      options_(std::move(options)) {}

WebsocketConnection::~WebsocketConnection() = default;

Awaitable<bool> WebsocketConnection::try_connect(std::exception_ptr& error) {
  std::unique_ptr<WebsocketClient> client;
  try {
    client = co_await connect_fn_();
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    client_.reset();
    co_await on_error_(error, false);
    co_return false;
  }
  if (closing_) {  // disconnect() ran while the connect was in flight
    client->abort();
    co_return false;
  }
  client_ = std::move(client);
  if (on_connected_) co_await on_connected_();
  co_return true;
}

Awaitable<void> WebsocketConnection::connect() {
  if (is_connected() || connecting_ || reconnecting_) co_return;
  closing_ = false;
  attempts_ = 0;
  bool ok;
  std::exception_ptr error;
  {
    FlagGuard guard(connecting_);
    ok = co_await try_connect(error);
  }
  if (closing_) co_return;  // disconnect() ran meanwhile
  // A failed first attempt is retried like a dropped connection, unless reporting it made the owner
  // unusable or the connection reconnects on demand only.
  bool retry = ok || (owner_.is_usable() && options_.reconnect_on_error);
  // A finished task (cancelled, or ended by an exception) must not block a new loop.
  if ((!receive_task_ || receive_task_->done) && retry) {
    reconnecting_ = !ok;  // so a connect() before the task runs doesn't start a second attempt
    receive_task_ = owner_.create_task(receive_task_handler(!ok), "websocket_receive");
  }
  start_keepalive();
}

void WebsocketConnection::connect_in_background() {
  if (is_connected() || connecting_ || reconnecting_ || (connect_task_ && !connect_task_->done)) return;
  connect_task_ = owner_.create_task(background_connect_handler(), "websocket_connect");
}

Awaitable<void> WebsocketConnection::background_connect_handler() {
  std::exception_ptr error;
  try {
    co_await connect();
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    logger::warning("{}: background connect failed: {}", owner_.name(), exception_message(error));
  }
}

Awaitable<void> WebsocketConnection::disconnect() {
  closing_ = true;
  // Whatever happens to the waits below, the client is released before this returns or rethrows.
  std::exception_ptr error;
  try {
    if (connect_task_) co_await owner_.cancel_task(std::exchange(connect_task_, nullptr));
    if (keepalive_task_) co_await owner_.cancel_task(std::exchange(keepalive_task_, nullptr));
    if (receive_task_) {
      auto task = std::exchange(receive_task_, nullptr);
      co_await owner_.cancel_task(task);
      if (!task->done) {
        // The task is stuck in a read or write; aborting completes it, and it leaves the client alone
        // because it sees `closing_`.
        if (client_) client_->abort();
        co_await owner_.cancel_task(task);
      }
    }
  } catch (...) {
    error = std::current_exception();
    if (client_) client_->abort();
  }
  if (!client_) {
    if (error) std::rethrow_exception(error);
    co_return;
  }
  auto client = std::exchange(client_, nullptr);
  if (!error) {
    try {
      co_await wait_for(client->close(), Seconds(options_.close_timeout));
    } catch (...) {
      error = std::current_exception();
    }
  }
  if (error) {
    client->abort();
    if (is_cancellation(error)) std::rethrow_exception(error);
    logger::debug("{}: websocket close did not finish cleanly: {}", owner_.name(), exception_message(error));
  }
}

Awaitable<void> WebsocketConnection::send_text(std::string text) { co_await send(false, std::move(text)); }

Awaitable<void> WebsocketConnection::send_binary(std::string data) { co_await send(true, std::move(data)); }

Awaitable<void> WebsocketConnection::send(bool binary, std::string data) {
  auto client = client_;  // keeps the client alive if the receive loop replaces it meanwhile
  if (!client || !client->is_open()) throw ConnectionError(owner_.name() + ": not connected");
  auto op = binary ? client->send_binary(std::move(data)) : client->send_text(std::move(data));
  if (!options_.send_timeout) {
    co_await std::move(op);
    co_return;
  }
  bool timed_out = false;
  try {
    co_await wait_for(std::move(op), Seconds(*options_.send_timeout));
  } catch (const TimeoutError&) {
    timed_out = true;
  }
  if (timed_out) {
    // The receive loop's pending read fails and it reconnects.
    logger::warning("{}: websocket send timed out after {}s, aborting the connection", owner_.name(),
                    *options_.send_timeout);
    client->abort();
    throw ConnectionError(owner_.name() + ": websocket send timed out");
  }
}

Awaitable<bool> WebsocketConnection::reconnect(std::exception_ptr last_error) {
  FlagGuard guard(reconnecting_);
  if (options_.on_reconnecting) {
    std::exception_ptr hook_error;
    try {
      co_await options_.on_reconnecting();
    } catch (...) {
      hook_error = std::current_exception();
    }
    if (hook_error) {
      if (is_cancellation(hook_error)) std::rethrow_exception(hook_error);
      logger::warning("{}: on_reconnecting failed: {}", owner_.name(), exception_message(hook_error));
    }
  }
  while (!closing_) {
    if (!owner_.is_usable()) {
      logger::error("{}: not reconnecting: the service is no longer usable", owner_.name());
      co_return false;
    }
    if (attempts_ >= options_.max_reconnect_attempts) break;
    int attempt = ++attempts_;
    logger::warning("{}: reconnecting, attempt {}/{}", owner_.name(), attempt, options_.max_reconnect_attempts);
    std::exception_ptr error;
    if (co_await try_connect(error)) {
      logger::info("{}: reconnected on attempt {}", owner_.name(), attempt);
      co_return true;
    }
    if (error) last_error = error;
    if (closing_) co_return false;
    // Reporting the failure may have shown that retrying can't fix it.
    if (!owner_.is_usable()) {
      logger::error("{}: abandoning reconnection: the service is no longer usable", owner_.name());
      co_return false;
    }
    if (attempts_ >= options_.max_reconnect_attempts) break;
    double wait = std::max(options_.reconnect_backoff_min_wait,
                           std::min(std::pow(2.0, attempt - 1), options_.reconnect_backoff_max_wait));
    co_await sleep(Seconds(wait));
  }
  if (closing_) co_return false;
  logger::error("{}: failed to reconnect after {} attempts", owner_.name(), options_.max_reconnect_attempts);
  if (!last_error) last_error = std::make_exception_ptr(ConnectionError(owner_.name() + ": connection lost"));
  co_await on_error_(last_error, true);
  co_return false;
}

Awaitable<void> WebsocketConnection::receive_task_handler(bool reconnect_first) {
  std::exception_ptr last_error;
  bool need_reconnect = reconnect_first;
  while (!closing_) {
    if (need_reconnect) {
      if (!co_await reconnect(last_error)) break;
      need_reconnect = false;
    }
    // The loop serves this client even if an on-demand connect() replaces client_ meanwhile.
    auto client = client_;
    std::exception_ptr error;
    try {
      while (client) {
        auto msg = co_await client->receive();
        attempts_ = 0;
        // A failing handler is the service's problem, not a lost connection.
        std::exception_ptr handler_error;
        try {
          co_await on_message_(std::move(msg));
        } catch (...) {
          handler_error = std::current_exception();
        }
        if (handler_error) {
          if (is_cancellation(handler_error)) std::rethrow_exception(handler_error);
          logger::warning("{}: error handling a websocket message: {}", owner_.name(), exception_message(handler_error));
          co_await on_error_(handler_error, false);
        }
      }
    } catch (...) {
      error = std::current_exception();
    }
    if (error && is_cancellation(error)) std::rethrow_exception(error);
    if (closing_) break;
    // A send in flight holds its own reference to the client, so dropping ours is safe.
    if (client) client->abort();
    if (client_ == client) {
      client_.reset();
    } else if (client_) {
      // connect() replaced the dead client while this loop was waking up: serve the new one.
      need_reconnect = false;
      continue;
    }
    if (!error) break;
    bool closed_normally = false;
    try {
      std::rethrow_exception(error);
    } catch (const WebsocketClosed&) {
      closed_normally = true;
    } catch (...) {
    }
    if (closed_normally) {
      logger::debug("{}: websocket closed by the server", owner_.name());
      break;
    }
    logger::warning("{}: websocket connection lost: {}", owner_.name(), exception_message(error));
    last_error = error;
    if (!options_.reconnect_on_error) {
      receive_task_ = nullptr;  // a service reconnecting on demand must be able to start a new loop
      co_await on_error_(error, false);
      co_return;
    }
    need_reconnect = true;
  }
  receive_task_ = nullptr;
}

void WebsocketConnection::start_keepalive() {
  if (keepalive_task_ || options_.keepalive_interval <= 0 || !options_.send_keepalive) return;
  keepalive_task_ = owner_.create_task(keepalive_task_handler(), "websocket_keepalive");
}

Awaitable<void> WebsocketConnection::keepalive_task_handler() {
  while (true) {
    co_await sleep(Seconds(options_.keepalive_interval));
    if (!is_connected()) continue;
    std::exception_ptr error;
    try {
      co_await options_.send_keepalive();
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      if (is_cancellation(error)) std::rethrow_exception(error);
      logger::warning("{}: keepalive failed: {}", owner_.name(), exception_message(error));
    }
  }
}

}  // namespace pipecat
