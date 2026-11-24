// A tiny WebSocket server on localhost for tests: records connections and messages.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// One accepted connection: what the client asked for and what it sent.
struct MockWebsocketConnection {
  std::string target;  ///< Path and query of the upgrade request.
  Headers headers;     ///< Headers of the upgrade request.
  std::vector<std::string> messages;  ///< Text messages received, in order.
  bool closed = false;

  std::string header(const std::string& name) const;
};

/// Listens on 127.0.0.1 on a free port. Each text message a client sends is passed to the handler,
/// and the strings it returns are sent back as text messages. Must be created and destroyed on the
/// io_context thread that runs the test. Destroying it stops listening.
class MockWebsocketServer {
 public:
  using Handler = std::function<std::vector<std::string>(const std::string& message)>;

  explicit MockWebsocketServer(Executor executor, Handler handler = nullptr);
  ~MockWebsocketServer();

  int port() const;
  /// "ws://127.0.0.1:<port>"
  std::string url() const;
  /// A copy of the connections accepted so far, in order. Refused handshakes are not listed.
  std::vector<MockWebsocketConnection> connections() const;

  /// Upgrade requests received so far, accepted or refused.
  int handshake_attempts() const;
  /// Answers the next `count` upgrade requests with HTTP `status` instead of accepting them.
  void refuse_handshakes(int status, int count = 1 << 30);
  /// Stops refusing.
  void accept_handshakes();
  /// Closes the connection at `index`: a normal close handshake, or when `abrupt` the socket is dropped.
  void close_connection(size_t index, bool abrupt = false);
  /// While set, accepted connections are not read from, so a client that writes enough fills the
  /// socket buffers and blocks. Set it before the client connects.
  void stall_reads(bool stall);
  /// Sends a text message to the connection at `index`.
  void send_text(size_t index, std::string text);

  struct State;  ///< Implementation detail, shared with the connection coroutines.

 private:
  std::shared_ptr<State> state_;
};

}  // namespace pipecat
