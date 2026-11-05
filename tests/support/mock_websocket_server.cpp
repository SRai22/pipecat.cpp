#include "pipecat/testing/mock_websocket_server.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <cctype>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;

namespace {
bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  return true;
}
}  // namespace

std::string MockWebsocketConnection::header(const std::string& name) const {
  for (auto& [k, v] : headers)
    if (iequals(k, name)) return v;
  return {};
}

struct MockWebsocketServer::State {
  State(Executor ex, Handler h)
      : acceptor(ex, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)), handler(std::move(h)) {}
  tcp::acceptor acceptor;
  Handler handler;
  std::vector<MockWebsocketConnection> connections;
};

namespace {

Awaitable<void> serve_connection(std::shared_ptr<MockWebsocketServer::State> state, tcp::socket socket) {
  boost::system::error_code ec;
  beast::flat_buffer buffer;
  http::request<http::string_body> request;
  co_await http::async_read(socket, buffer, request, asio::redirect_error(asio::use_awaitable, ec));
  if (ec || !websocket::is_upgrade(request)) co_return;

  size_t index = state->connections.size();
  state->connections.emplace_back();
  state->connections[index].target = std::string(request.target());
  for (auto& f : request)
    state->connections[index].headers.emplace_back(std::string(f.name_string()), std::string(f.value()));

  websocket::stream<tcp::socket> ws(std::move(socket));
  co_await ws.async_accept(request, asio::redirect_error(asio::use_awaitable, ec));
  if (ec) co_return;

  while (true) {
    beast::flat_buffer incoming;
    co_await ws.async_read(incoming, asio::redirect_error(asio::use_awaitable, ec));
    if (ec) break;
    auto text = beast::buffers_to_string(incoming.data());
    state->connections[index].messages.push_back(text);
    if (!state->handler) continue;
    std::vector<std::string> replies;
    try {
      replies = state->handler(text);
    } catch (...) {
      // A throwing handler answers nothing; the test sees the missing reply.
    }
    for (auto& reply : replies) {
      ws.text(true);
      co_await ws.async_write(asio::buffer(reply), asio::redirect_error(asio::use_awaitable, ec));
      if (ec) break;
    }
    if (ec) break;
  }
  state->connections[index].closed = true;
}

}  // namespace

MockWebsocketServer::MockWebsocketServer(Executor executor, Handler handler)
    : state_(std::make_shared<State>(executor, std::move(handler))) {
  auto state = state_;
  asio::co_spawn(
      executor,
      [state]() -> Awaitable<void> {
        while (true) {
          boost::system::error_code ec;
          auto socket = co_await state->acceptor.async_accept(asio::redirect_error(asio::use_awaitable, ec));
          if (ec) co_return;  // closed
          asio::co_spawn(state->acceptor.get_executor(), serve_connection(state, std::move(socket)), asio::detached);
        }
      },
      asio::detached);
}

MockWebsocketServer::~MockWebsocketServer() {
  boost::system::error_code ec;
  state_->acceptor.close(ec);
}

int MockWebsocketServer::port() const { return state_->acceptor.local_endpoint().port(); }

std::string MockWebsocketServer::url() const { return "ws://127.0.0.1:" + std::to_string(port()); }

std::vector<MockWebsocketConnection> MockWebsocketServer::connections() const { return state_->connections; }

}  // namespace pipecat
