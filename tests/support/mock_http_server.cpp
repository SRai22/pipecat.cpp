#include "pipecat/testing/mock_http_server.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <cctype>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

namespace {
bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  return true;
}
}  // namespace

std::string MockHttpRequest::header(const std::string& name) const {
  for (auto& [k, v] : headers)
    if (iequals(k, name)) return v;
  return {};
}

struct MockHttpServer::State {
  explicit State(Executor ex, Handler h) : acceptor(ex, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)), handler(std::move(h)) {}
  tcp::acceptor acceptor;
  Handler handler;
  std::vector<MockHttpRequest> requests;
};

namespace {

Awaitable<void> serve_connection(std::shared_ptr<MockHttpServer::State> state, tcp::socket socket);

}

MockHttpServer::MockHttpServer(Executor executor, Handler handler)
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

MockHttpServer::MockHttpServer(Executor executor, MockHttpResponse response)
    : MockHttpServer(std::move(executor), [response](const MockHttpRequest&) { return response; }) {}

MockHttpServer::~MockHttpServer() {
  boost::system::error_code ec;
  state_->acceptor.close(ec);
}

int MockHttpServer::port() const { return state_->acceptor.local_endpoint().port(); }

std::string MockHttpServer::url(const std::string& path) const {
  return "http://127.0.0.1:" + std::to_string(port()) + path;
}

std::vector<MockHttpRequest> MockHttpServer::requests() const { return state_->requests; }

namespace {

Awaitable<void> serve_connection(std::shared_ptr<MockHttpServer::State> state, tcp::socket socket) {
  boost::system::error_code ec;
  beast::flat_buffer buffer;
  http::request_parser<http::string_body> parser;
  parser.body_limit(boost::none);
  co_await http::async_read(socket, buffer, parser, asio::redirect_error(asio::use_awaitable, ec));
  if (ec) co_return;
  auto& req = parser.get();

  MockHttpRequest recorded;
  recorded.method = std::string(req.method_string());
  recorded.target = std::string(req.target());
  for (auto& f : req) recorded.headers.emplace_back(std::string(f.name_string()), std::string(f.value()));
  recorded.body = req.body();
  state->requests.push_back(recorded);

  MockHttpResponse answer;
  try {
    answer = state->handler(recorded);
  } catch (const std::exception& e) {
    answer.status = 500;
    answer.body = std::string("mock handler threw: ") + e.what();
    answer.content_type = "text/plain";
  }
  if (answer.delay_secs > 0) co_await sleep(Seconds(answer.delay_secs));
  http::response<http::string_body> res{static_cast<http::status>(answer.status), req.version()};
  res.set(http::field::content_type, answer.content_type);
  for (auto& [k, v] : answer.headers) res.set(k, v);
  res.body() = std::move(answer.body);
  res.keep_alive(false);
  res.prepare_payload();
  co_await http::async_write(socket, res, asio::redirect_error(asio::use_awaitable, ec));
  socket.shutdown(tcp::socket::shutdown_both, ec);
}

}  // namespace

}  // namespace pipecat
