#include "pipecat/services/websocket_service.hpp"

#include <algorithm>

#include "pipecat/utils/errors.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
constexpr int MAX_RECONNECT_ATTEMPTS = 3;
}

WebsocketConnection::WebsocketConnection(BaseObject& owner, ConnectFn connect, MessageFn on_message, ErrorFn on_error,
                                         ConnectedFn on_connected, bool reconnect_on_error)
    : owner_(owner),
      connect_fn_(std::move(connect)),
      on_message_(std::move(on_message)),
      on_error_(std::move(on_error)),
      on_connected_(std::move(on_connected)),
      reconnect_on_error_(reconnect_on_error) {}

WebsocketConnection::~WebsocketConnection() = default;

Awaitable<bool> WebsocketConnection::try_connect() {
  std::exception_ptr error;
  try {
    client_ = co_await connect_fn_();
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    client_.reset();
    co_await on_error_(error);
    co_return false;
  }
  if (on_connected_) co_await on_connected_();
  co_return true;
}

Awaitable<void> WebsocketConnection::connect() {
  if (is_connected()) co_return;
  closing_ = false;
  if (co_await try_connect() && !receive_task_)
    receive_task_ = owner_.create_task(receive_task_handler(), "websocket_receive");
}

Awaitable<void> WebsocketConnection::disconnect() {
  closing_ = true;
  if (receive_task_) co_await owner_.cancel_task(std::exchange(receive_task_, nullptr));
  if (client_) {
    std::exception_ptr error;
    try {
      co_await client_->close();
    } catch (...) {
      error = std::current_exception();
    }
    if (error && is_cancellation(error)) std::rethrow_exception(error);
    client_.reset();
  }
}

Awaitable<void> WebsocketConnection::send_text(std::string text) {
  if (!is_connected()) co_await connect();
  if (!client_) throw ConnectionError(owner_.name() + ": not connected");
  co_await client_->send_text(std::move(text));
}

Awaitable<void> WebsocketConnection::send_binary(std::string data) {
  if (!is_connected()) co_await connect();
  if (!client_) throw ConnectionError(owner_.name() + ": not connected");
  co_await client_->send_binary(std::move(data));
}

Awaitable<void> WebsocketConnection::receive_task_handler() {
  int attempts = 0;
  while (!closing_) {
    std::exception_ptr error;
    try {
      while (client_) {
        auto msg = co_await client_->receive();
        attempts = 0;
        co_await on_message_(std::move(msg));
      }
    } catch (...) {
      error = std::current_exception();
    }
    if (error && is_cancellation(error)) std::rethrow_exception(error);
    if (closing_) break;
    client_.reset();
    if (error) logger::warning("{}: websocket connection lost: {}", owner_.name(), exception_message(error));
    if (!reconnect_on_error_ || ++attempts > MAX_RECONNECT_ATTEMPTS) {
      if (error) co_await on_error_(error);
      break;
    }
    co_await sleep(Seconds(std::min(4.0, 0.5 * (1 << (attempts - 1)))));
    logger::debug("{}: reconnecting (attempt {})", owner_.name(), attempts);
    co_await try_connect();
  }
  receive_task_ = nullptr;
}

}  // namespace pipecat
