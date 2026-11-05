// A tiny HTTP server on localhost for tests: records requests, answers with a canned response.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/network.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct MockHttpRequest {
  std::string method;
  std::string target;  ///< Path and query.
  Headers headers;
  std::string body;

  /// The first header with this name (case-insensitive), or "".
  std::string header(const std::string& name) const;
};

struct MockHttpResponse {
  int status = 200;
  std::string body;
  std::string content_type = "application/json";
  Headers headers;
  /// Seconds to wait before answering (to test client timeouts).
  double delay_secs = 0;
};

/// Listens on 127.0.0.1 on a free port and serves each connection one request at a time, then
/// closes it (the way `HttpClient` uses connections). A handler that throws is answered with 500. Must be created and destroyed on the
/// io_context thread that runs the test. Destroying it stops the server.
class MockHttpServer {
 public:
  using Handler = std::function<MockHttpResponse(const MockHttpRequest&)>;

  MockHttpServer(Executor executor, Handler handler);
  /// Answers every request with `response`.
  MockHttpServer(Executor executor, MockHttpResponse response);
  ~MockHttpServer();

  int port() const;
  /// "http://127.0.0.1:<port><path>"
  std::string url(const std::string& path = "/") const;
  /// A copy of the requests received so far, in arrival order.
  std::vector<MockHttpRequest> requests() const;

  struct State;  ///< Implementation detail, shared with the connection coroutines.

 private:
  std::shared_ptr<State> state_;
};

}  // namespace pipecat
