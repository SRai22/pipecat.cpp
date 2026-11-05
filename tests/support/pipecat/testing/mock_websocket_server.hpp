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
  /// A copy of the connections accepted so far, in order.
  std::vector<MockWebsocketConnection> connections() const;

  struct State;  ///< Implementation detail, shared with the connection coroutines.

 private:
  std::shared_ptr<State> state_;
};

}  // namespace pipecat
