// HTTP(S) and WebSocket clients on Boost.Beast, for services.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/ssl/context.hpp>

#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct Url {
  std::string scheme;  ///< http, https, ws or wss
  std::string host;
  std::string port;
  std::string target;  ///< path and query, at least "/"
  bool secure() const { return scheme == "https" || scheme == "wss"; }
};

/// Parses an absolute URL. Throws std::invalid_argument on malformed input.
Url parse_url(std::string_view url);

/// Percent-encodes a query parameter value.
std::string url_encode(std::string_view value);

using Headers = std::vector<std::pair<std::string, std::string>>;

struct HttpResponse {
  int status = 0;
  Headers headers;
  std::string body;
};

/// Builds a `multipart/form-data` request body: text fields (a name may repeat) and file parts.
class MultipartForm {
 public:
  /// A random boundary is generated when `boundary` is empty.
  explicit MultipartForm(std::string boundary = {});

  MultipartForm& add_field(std::string name, std::string value);
  MultipartForm& add_file(std::string name, std::string filename, std::string content_type, std::string data);

  /// "multipart/form-data; boundary=...", for the Content-Type header.
  std::string content_type() const;
  /// The encoded body, parts in the order they were added.
  std::string body() const;
  const std::string& boundary() const { return boundary_; }

 private:
  std::string boundary_;
  std::string body_;
};

/// Sends HTTP requests. Each request opens its own connection; services
/// keep long-lived streams on WebSockets.
class HttpClient {
 public:
  /// Sends a request and reads the whole response. Non-2xx responses throw
  /// HttpError carrying the status and body; connection failures throw
  /// ConnectionError. `timeout` bounds the whole exchange. A failure to connect, or a 429, 500, 502, 503 or 504
  /// answer, is retried up to `retries` times with a short backoff; a timeout never is.
  static Awaitable<HttpResponse> request(std::string method, std::string url, Headers headers = {},
                                         std::string body = {}, Seconds timeout = Seconds(30), int retries = 2);

  /// Sends a request and hands the response body to `on_data` as it arrives.
  /// `idle_timeout` bounds each wait on the server, not the whole response. Retries as `request()` does, but only
  /// while no data has reached `on_data`.
  static Awaitable<int> stream(std::string method, std::string url, Headers headers, std::string body,
                               std::function<Awaitable<void>(std::string_view)> on_data,
                               Seconds connect_timeout = Seconds(30), Seconds idle_timeout = Seconds(120), int retries = 2);

  static Awaitable<HttpResponse> post_json(std::string url, Headers headers, std::string json_body) {
    headers.emplace_back("Content-Type", "application/json");
    co_return co_await request("POST", std::move(url), std::move(headers), std::move(json_body));
  }

  /// POSTs a multipart form. Same error behavior as `request()`.
  static Awaitable<HttpResponse> post_multipart(std::string url, Headers headers, MultipartForm form,
                                                Seconds timeout = Seconds(30), int retries = 2) {
    headers.emplace_back("Content-Type", form.content_type());
    co_return co_await request("POST", std::move(url), std::move(headers), form.body(), timeout, retries);
  }

 private:
  static Awaitable<HttpResponse> request_once(std::string method, std::string url, Headers headers, std::string body,
                                              Seconds timeout);
  static Awaitable<int> stream_once(std::string method, std::string url, Headers headers, std::string body,
                                    std::function<Awaitable<void>(std::string_view)> on_data, Seconds connect_timeout,
                                    Seconds idle_timeout);
};

/// Splits a Server-Sent Events stream into events.
class SSEParser {
 public:
  struct Event {
    std::string event;
    std::string data;
  };
  /// Feeds raw bytes and returns the events completed by them.
  std::vector<Event> feed(std::string_view chunk);

 private:
  std::string buffer_;
  Event current_;
};

/// A WebSocket message.
struct WebsocketMessage {
  bool binary = false;
  std::string data;
};

/// A WebSocket client connection (ws:// or wss://).
class WebsocketClient {
 public:
  virtual ~WebsocketClient() = default;

  /// Connects. Throws HttpError if the handshake is refused, ConnectionError otherwise.
  static Awaitable<std::unique_ptr<WebsocketClient>> connect(std::string url, Headers headers = {},
                                                             Seconds timeout = Seconds(30));
  /// Completes the server side of the handshake on a socket a web server accepted.
  static Awaitable<std::unique_ptr<WebsocketClient>> accept(asio::ip::tcp::socket socket);

  virtual Awaitable<void> send_text(std::string text) = 0;
  virtual Awaitable<void> send_binary(std::string data) = 0;
  /// Waits for the next message. Throws `WebsocketClosed` when the peer closes normally and
  /// `ConnectionError` when the connection was aborted.
  virtual Awaitable<WebsocketMessage> receive() = 0;
  virtual Awaitable<void> close() = 0;
  virtual bool is_open() const = 0;
  /// Drops the transport at once, without a close handshake. Safe with a read or write pending: they
  /// fail with `ConnectionError`, and the object stays valid until it is destroyed. `is_open()` is false
  /// from here on.
  virtual void abort() = 0;
};

namespace detail {
/// Shared TLS context with the system's trusted roots.
asio::ssl::context& tls_context();
}  // namespace detail

}  // namespace pipecat
