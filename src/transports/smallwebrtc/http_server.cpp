#ifdef PIPECAT_WITH_WEBRTC

#include "pipecat/transports/smallwebrtc/http_server.hpp"

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <format>
#include <random>
#include <regex>

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
using tcp = asio::ip::tcp;

namespace {

using Response = http::response<http::string_body>;

Response reply(http::status status, const json::value& body) {
  Response res{status, 11};
  res.set(http::field::content_type, "application/json");
  res.body() = json::serialize(body);
  return res;
}

Response error_reply(http::status status, const std::string& detail) {
  return reply(status, json::object{{"detail", detail}});
}

/// The `<id>` of `/sessions/<id>/api/offer`, or empty.
std::string session_of(std::string_view target) {
  static const std::regex pattern(R"(^/sessions/([^/]+)/api/offer$)");
  auto path = target.substr(0, target.find('?'));
  std::match_results<std::string_view::const_iterator> m;
  return std::regex_match(path.begin(), path.end(), m, pattern) ? m[1].str() : std::string();
}

/// `/api/offer`, or `/sessions/<id>/api/offer`.
bool is_offer_path(std::string_view target) {
  static const std::regex pattern(R"(^(/sessions/[^/]+)?/api/offer$)");
  auto path = target.substr(0, target.find('?'));
  return std::regex_match(path.begin(), path.end(), pattern);
}

}  // namespace

struct SmallWebRTCHttpServer::Impl {
  std::shared_ptr<SmallWebRTCRequestHandler> handler;
  SmallWebRTCRequestHandler::ConnectionCallback on_connection;
  std::string host;
  int requested_port;
  std::atomic<int> bound_port{0};
  // What each `/start` was sent, for the offer that follows under that session. Bounded: sessions that never
  // connect must not pile up.
  std::mutex sessions_mutex;
  std::map<std::string, json::value> session_data;
  std::deque<std::string> session_order;

  Awaitable<Response> route(const http::request<http::string_body>& req) {
    std::string_view target = req.target();
    auto method = req.method();
    try {
      if (method == http::verb::options) co_return Response{http::status::no_content, 11};
      if (method == http::verb::get && target == "/status") {
        co_return reply(http::status::ok, json::object{{"status", "ready"}, {"transports", json::array{"webrtc"}}});
      }
      if (method == http::verb::post && target == "/start") {
        std::random_device rd;
        std::string id;
        for (int i = 0; i < 16; ++i) id += std::format("{:02x}", rd() & 0xFF);
        boost::system::error_code ec;
        auto data = req.body().empty() ? json::value() : json::parse(req.body(), ec);
        if (!ec && !data.is_null()) {
          std::lock_guard lock(sessions_mutex);
          session_data[id] = std::move(data);
          session_order.push_back(id);
          while (session_order.size() > 64) {
            session_data.erase(session_order.front());
            session_order.pop_front();
          }
        }
        co_return reply(http::status::ok, json::object{{"sessionId", id}});
      }
      if (is_offer_path(target) && (method == http::verb::post || method == http::verb::patch)) {
        boost::system::error_code ec;
        auto body = json::parse(req.body(), ec);
        if (ec) co_return error_reply(http::status::unprocessable_entity, "invalid JSON: " + ec.message());
        if (method == http::verb::post) {
          auto request = SmallWebRTCRequest::from_json(body);
          if (request.request_data.is_null()) {
            // The client gave its settings to /start, as the Python runner's clients do.
            std::lock_guard lock(sessions_mutex);
            if (auto it = session_data.find(session_of(target)); it != session_data.end())
              request.request_data = it->second;
          }
          auto answer = co_await handler->handle_web_request(std::move(request), on_connection);
          co_return reply(http::status::ok,
                          json::object{{"sdp", answer.sdp}, {"type", answer.type}, {"pc_id", answer.pc_id}});
        }
        co_await handler->handle_patch_request(SmallWebRTCPatchRequest::from_json(body));
        co_return reply(http::status::ok, json::object{{"status", "success"}});
      }
      co_return error_reply(http::status::not_found, "Not Found");
    } catch (const SmallWebRTCRequestError& e) {
      co_return error_reply(static_cast<http::status>(e.status), e.what());
    } catch (const std::invalid_argument& e) {
      co_return error_reply(http::status::unprocessable_entity, e.what());
    } catch (const std::exception& e) {
      logger::error("SmallWebRTC request failed: {}", e.what());
      co_return error_reply(http::status::internal_server_error, "Internal Server Error");
    }
  }

  Awaitable<void> serve_connection(tcp::socket socket) {
    beast::tcp_stream stream(std::move(socket));
    beast::flat_buffer buffer;
    boost::system::error_code ec;
    while (true) {
      http::request_parser<http::string_body> parser;
      parser.body_limit(1 << 20);  // an SDP offer is a few kilobytes
      stream.expires_after(std::chrono::seconds(30));
      co_await http::async_read(stream, buffer, parser, asio::redirect_error(asio::use_awaitable, ec));
      if (ec) break;
      auto req = parser.release();
      auto res = co_await route(req);
      res.set(http::field::access_control_allow_origin, "*");
      res.set(http::field::access_control_allow_methods, "*");
      res.set(http::field::access_control_allow_headers, "*");
      res.keep_alive(req.keep_alive());
      res.prepare_payload();
      co_await http::async_write(stream, res, asio::redirect_error(asio::use_awaitable, ec));
      if (ec || !res.keep_alive()) break;
    }
    stream.socket().shutdown(tcp::socket::shutdown_send, ec);
  }

  Awaitable<void> run() {
    auto ex = co_await asio::this_coro::executor;
    tcp::resolver resolver(ex);
    auto endpoints = co_await resolver.async_resolve(host, std::to_string(requested_port), asio::use_awaitable);
    auto endpoint = endpoints.begin()->endpoint();
    tcp::acceptor acceptor(ex);
    acceptor.open(endpoint.protocol());
    acceptor.set_option(asio::socket_base::reuse_address(true));
    acceptor.bind(endpoint);
    acceptor.listen();
    bound_port = acceptor.local_endpoint().port();
    logger::info("SmallWebRTC signalling on http://{}:{}", host, bound_port.load());
    while (true) {
      auto socket = co_await acceptor.async_accept(asio::use_awaitable);
      asio::co_spawn(
          ex,
          [](Impl* self, tcp::socket s) -> Awaitable<void> {
            try {
              co_await self->serve_connection(std::move(s));
            } catch (const std::exception& e) {
              logger::debug("SmallWebRTC HTTP connection ended: {}", e.what());
            }
          }(this, std::move(socket)),
          asio::detached);
    }
  }
};

SmallWebRTCHttpServer::SmallWebRTCHttpServer(std::shared_ptr<SmallWebRTCRequestHandler> handler,
                                             SmallWebRTCRequestHandler::ConnectionCallback on_connection,
                                             std::string host, int port)
    : impl_(std::make_unique<Impl>()) {
  impl_->handler = std::move(handler);
  impl_->on_connection = std::move(on_connection);
  impl_->host = std::move(host);
  impl_->requested_port = port;
}

SmallWebRTCHttpServer::~SmallWebRTCHttpServer() = default;

Awaitable<void> SmallWebRTCHttpServer::run() { co_await impl_->run(); }

int SmallWebRTCHttpServer::port() const { return impl_->bound_port; }

}  // namespace pipecat

#endif  // PIPECAT_WITH_WEBRTC
