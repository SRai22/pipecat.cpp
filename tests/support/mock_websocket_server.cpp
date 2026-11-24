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

namespace {
/// How a test reaches into a running connection.
struct Control {
  std::shared_ptr<websocket::stream<tcp::socket>> ws;  // shared so a close in flight outlives the serve loop
  bool alive = false;
};
}  // namespace

struct MockWebsocketServer::State {
  State(Executor ex, Handler h)
      : acceptor(ex, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)), handler(std::move(h)) {}
  tcp::acceptor acceptor;
  Handler handler;
  std::vector<MockWebsocketConnection> connections;
  std::vector<std::shared_ptr<Control>> controls;
  int attempts = 0;
  int refusal_status = 0;
  int refusals_left = 0;
  bool stalled = false;
};

namespace {

Awaitable<void> serve_connection(std::shared_ptr<MockWebsocketServer::State> state, tcp::socket socket) {
  boost::system::error_code ec;
  beast::flat_buffer buffer;
  http::request<http::string_body> request;
  co_await http::async_read(socket, buffer, request, asio::redirect_error(asio::use_awaitable, ec));
  if (ec || !websocket::is_upgrade(request)) co_return;

  ++state->attempts;
  if (state->refusals_left > 0) {
    --state->refusals_left;
    http::response<http::string_body> refusal{static_cast<http::status>(state->refusal_status), request.version()};
    refusal.prepare_payload();
    refusal.keep_alive(false);
    co_await http::async_write(socket, refusal, asio::redirect_error(asio::use_awaitable, ec));
    socket.shutdown(tcp::socket::shutdown_both, ec);
    co_return;
  }

  size_t index = state->connections.size();
  state->connections.emplace_back();
  auto control = std::make_shared<Control>();
  state->controls.push_back(control);
  state->connections[index].target = std::string(request.target());
  for (auto& f : request)
    state->connections[index].headers.emplace_back(std::string(f.name_string()), std::string(f.value()));

  auto stream = std::make_shared<websocket::stream<tcp::socket>>(std::move(socket));
  auto& ws = *stream;
  co_await ws.async_accept(request, asio::redirect_error(asio::use_awaitable, ec));
  if (ec) co_return;
  control->ws = stream;
  control->alive = true;

  while (true) {
    while (state->stalled) co_await sleep(Seconds(0.01));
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
  control->alive = false;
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
  // Drop the open connections so their coroutines end instead of waiting on a client.
  for (auto& c : state_->controls)
    if (c->alive) beast::get_lowest_layer(*c->ws).close(ec);
}

int MockWebsocketServer::handshake_attempts() const { return state_->attempts; }

void MockWebsocketServer::refuse_handshakes(int status, int count) {
  state_->refusal_status = status;
  state_->refusals_left = count;
}

void MockWebsocketServer::accept_handshakes() { state_->refusals_left = 0; }

void MockWebsocketServer::stall_reads(bool stall) { state_->stalled = stall; }

void MockWebsocketServer::close_connection(size_t index, bool abrupt) {
  if (index >= state_->controls.size() || !state_->controls[index]->alive) return;
  auto control = state_->controls[index];
  if (abrupt) {
    boost::system::error_code ec;
    beast::get_lowest_layer(*control->ws).close(ec);
    return;
  }
  asio::co_spawn(
      state_->acceptor.get_executor(),
      [control]() -> Awaitable<void> {
        if (!control->alive) co_return;
        boost::system::error_code ec;
        co_await control->ws->async_close(websocket::close_code::normal, asio::redirect_error(asio::use_awaitable, ec));
      },
      asio::detached);
}

void MockWebsocketServer::send_text(size_t index, std::string text) {
  if (index >= state_->controls.size() || !state_->controls[index]->alive) return;
  auto control = state_->controls[index];
  asio::co_spawn(
      state_->acceptor.get_executor(),
      [control, text = std::move(text)]() -> Awaitable<void> {
        if (!control->alive) co_return;
        boost::system::error_code ec;
        control->ws->text(true);
        co_await control->ws->async_write(asio::buffer(text), asio::redirect_error(asio::use_awaitable, ec));
      },
      asio::detached);
}

int MockWebsocketServer::port() const { return state_->acceptor.local_endpoint().port(); }

std::string MockWebsocketServer::url() const { return "ws://127.0.0.1:" + std::to_string(port()); }

std::vector<MockWebsocketConnection> MockWebsocketServer::connections() const { return state_->connections; }

}  // namespace pipecat
