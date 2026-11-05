// A WebSocket connection a service keeps open, with reconnection.
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "pipecat/utils/base_object.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Owns a service's WebSocket: connects, runs the receive loop, and
/// reconnects with exponential backoff when the connection drops.
class WebsocketConnection {
 public:
  using ConnectFn = std::function<Awaitable<std::unique_ptr<WebsocketClient>>()>;
  using MessageFn = std::function<Awaitable<void>(WebsocketMessage)>;
  using ErrorFn = std::function<Awaitable<void>(std::exception_ptr)>;
  using ConnectedFn = std::function<Awaitable<void>()>;

  WebsocketConnection(BaseObject& owner, ConnectFn connect, MessageFn on_message, ErrorFn on_error,
                      ConnectedFn on_connected = nullptr, bool reconnect_on_error = true);
  ~WebsocketConnection();

  /// Connects and starts receiving. Errors go to `on_error`.
  Awaitable<void> connect();
  Awaitable<void> disconnect();
  bool is_connected() const { return client_ && client_->is_open(); }
  /// Sends text, reconnecting first if needed.
  Awaitable<void> send_text(std::string text);
  Awaitable<void> send_binary(std::string data);

 private:
  Awaitable<void> receive_task_handler();
  Awaitable<bool> try_connect();

  BaseObject& owner_;
  ConnectFn connect_fn_;
  MessageFn on_message_;
  ErrorFn on_error_;
  ConnectedFn on_connected_;
  bool reconnect_on_error_;
  std::unique_ptr<WebsocketClient> client_;
  Task receive_task_;
  bool closing_ = false;
};

}  // namespace pipecat
