// A WebSocket connection a service keeps open, with reconnection.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct WebsocketConnectionOptions {
  using HookFn = std::function<Awaitable<void>()>;

  /// Reconnect when the connection drops. When false a drop is reported (not permanent), and the
  /// service reconnects on demand.
  bool reconnect_on_error = true;
  /// Attempts in a row before giving up and reporting a permanent error. Reset by an incoming message.
  int max_reconnect_attempts = 3;
  /// Wait after a failed attempt: 2^(attempt-1) seconds, clamped to this range.
  double reconnect_backoff_min_wait = 4.0;
  double reconnect_backoff_max_wait = 10.0;
  /// Bound on each send, in seconds; on timeout the transport is aborted and the receive loop
  /// reconnects. nullopt: unbounded.
  std::optional<double> send_timeout = 5.0;
  /// Bound on the close handshake in `disconnect()`, in seconds.
  double close_timeout = 2.0;
  /// Seconds between keepalive ticks; 0 for none. Needs `send_keepalive`.
  double keepalive_interval = 0;
  /// Called on each tick while connected. An exception is logged and the next tick still runs.
  HookFn send_keepalive;
  /// Called before each receive-loop reconnect, but not on the first connect or an on-demand `connect()`.
  HookFn on_reconnecting;
};

/// Owns a service's WebSocket: connects, runs the receive loop, and reconnects with backoff when
/// the connection drops or the first connect fails.
///
/// Sends never connect. A service that sends reopens a closed connection itself with `connect()`.
class WebsocketConnection {
 public:
  using ConnectFn = std::function<Awaitable<std::unique_ptr<WebsocketClient>>()>;
  using MessageFn = std::function<Awaitable<void>(WebsocketMessage)>;
  /// `permanent` is true when the connection gave up reconnecting.
  using ErrorFn = std::function<Awaitable<void>(std::exception_ptr, bool permanent)>;
  using ConnectedFn = std::function<Awaitable<void>()>;

  WebsocketConnection(FrameProcessor& owner, ConnectFn connect, MessageFn on_message, ErrorFn on_error,
                      ConnectedFn on_connected = nullptr, WebsocketConnectionOptions options = {});
  ~WebsocketConnection();

  /// Connects and starts receiving. A no-op while connected or while a reconnect is in progress. A
  /// failed attempt is reported to `on_error` and retried by the receive loop.
  Awaitable<void> connect();
  /// Closes the connection and stops the receive loop. The connection is gone when this returns, even
  /// if it is cancelled.
  Awaitable<void> disconnect();
  /// Starts `connect()` in a task and returns at once, for callers that must not wait for the handshake
  /// (a processor's `process_frame`). A no-op while connected or connecting.
  void connect_in_background();
  bool is_connected() const { return client_ && client_->is_open(); }
  /// Throws `ConnectionError` when not connected, or when the send times out (the transport is then
  /// aborted).
  Awaitable<void> send_text(std::string text);
  Awaitable<void> send_binary(std::string data);

 private:
  Awaitable<void> send(bool binary, std::string data);
  Awaitable<void> receive_task_handler(bool reconnect_first);
  Awaitable<void> keepalive_task_handler();
  Awaitable<void> background_connect_handler();
  Awaitable<bool> try_connect(std::exception_ptr& error);
  Awaitable<bool> reconnect(std::exception_ptr last_error);
  void start_keepalive();

  FrameProcessor& owner_;
  ConnectFn connect_fn_;
  MessageFn on_message_;
  ErrorFn on_error_;
  ConnectedFn on_connected_;
  WebsocketConnectionOptions options_;
  // Shared so a send in flight keeps the client alive if the receive loop replaces it.
  std::shared_ptr<WebsocketClient> client_;
  Task receive_task_;
  Task keepalive_task_;
  Task connect_task_;
  bool closing_ = false;
  bool connecting_ = false;
  bool reconnecting_ = false;
  int attempts_ = 0;
};

}  // namespace pipecat
