#include "pipecat/utils/network.hpp"

#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <boost/algorithm/string/predicate.hpp>

#include <cctype>
#include <format>
#include <random>
#include <stdexcept>

#ifdef _WIN32
#include <wincrypt.h>
#include <windows.h>
#endif

#include "pipecat/utils/errors.hpp"
#include "pipecat/utils/logger.hpp"
#include "pipecat/utils/security/redaction.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;

Url parse_url(std::string_view url) {
  Url u;
  auto sep = url.find("://");
  if (sep == std::string_view::npos) throw std::invalid_argument("invalid URL: " + std::string(url));
  u.scheme = std::string(url.substr(0, sep));
  for (auto& c : u.scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  auto rest = url.substr(sep + 3);
  auto slash = rest.find_first_of("/?");
  auto authority = rest.substr(0, slash);
  u.target = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
  if (!u.target.empty() && u.target[0] == '?') u.target = "/" + u.target;
  if (auto at = authority.rfind('@'); at != std::string_view::npos) authority = authority.substr(at + 1);
  auto colon = authority.rfind(':');
  if (colon != std::string_view::npos && authority.find(']') == std::string_view::npos) {
    u.host = std::string(authority.substr(0, colon));
    u.port = std::string(authority.substr(colon + 1));
  } else {
    u.host = std::string(authority);
    u.port = u.secure() ? "443" : "80";
  }
  if (u.host.empty()) throw std::invalid_argument("invalid URL host: " + std::string(url));
  return u;
}

std::string url_encode(std::string_view value) {
  std::string out;
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += std::format("%{:02X}", c);
    }
  }
  return out;
}

namespace {

/// A header value with line breaks replaced, so it cannot start another header.
std::string single_line(std::string_view value) {
  std::string out(value);
  for (auto& c : out)
    if (c == '\r' || c == '\n') c = ' ';
  return out;
}

/// Header parameter value (field or file name): quotes and line breaks would end the value early.
std::string quote_param(std::string_view value) {
  std::string out;
  for (char c : value) {
    if (c == '"') {
      out += "%22";
    } else if (c == '\r' || c == '\n') {
      out += ' ';
    } else {
      out += c;
    }
  }
  return out;
}

std::string random_boundary() {
  static constexpr char digits[] = "0123456789abcdef";
  std::random_device rd;
  std::string out = "----pipecat";
  for (int i = 0; i < 24; ++i) out += digits[rd() % 16];
  return out;
}

}  // namespace

MultipartForm::MultipartForm(std::string boundary) : boundary_(boundary.empty() ? random_boundary() : std::move(boundary)) {}

MultipartForm& MultipartForm::add_field(std::string name, std::string value) {
  body_ += std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"\r\n\r\n", boundary_, quote_param(name));
  body_ += value;
  body_ += "\r\n";
  return *this;
}

MultipartForm& MultipartForm::add_file(std::string name, std::string filename, std::string content_type,
                                       std::string data) {
  body_ += std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"; filename=\"{}\"\r\nContent-Type: {}\r\n\r\n",
                       boundary_, quote_param(name), quote_param(filename), single_line(content_type));
  body_ += data;
  body_ += "\r\n";
  return *this;
}

std::string MultipartForm::content_type() const { return "multipart/form-data; boundary=" + boundary_; }

std::string MultipartForm::body() const { return body_ + std::format("--{}--\r\n", boundary_); }

namespace detail {

asio::ssl::context& tls_context() {
  static asio::ssl::context ctx = [] {
    asio::ssl::context c(asio::ssl::context::tls_client);
    c.set_verify_mode(asio::ssl::verify_peer);
#ifdef _WIN32
    // OpenSSL doesn't read the Windows certificate store; copy its roots in.
    X509_STORE* store = SSL_CTX_get_cert_store(c.native_handle());
    if (HCERTSTORE sys = CertOpenSystemStoreW(0, L"ROOT")) {
      for (PCCERT_CONTEXT cert = nullptr; (cert = CertEnumCertificatesInStore(sys, cert));) {
        const unsigned char* p = cert->pbCertEncoded;
        if (X509* x = d2i_X509(nullptr, &p, cert->cbCertEncoded)) {
          X509_STORE_add_cert(store, x);
          X509_free(x);
        }
      }
      CertCloseStore(sys, 0);
    }
#else
    c.set_default_verify_paths();
#endif
    return c;
  }();
  return ctx;
}

}  // namespace detail

namespace {

/// Holds writes on a connection to one at a time.
class AsyncMutex {
 public:
  Awaitable<void> lock() {
    while (locked_) co_await cond_.wait();
    locked_ = true;
  }
  void unlock() {
    locked_ = false;
    cond_.notify_one();
  }

 private:
  bool locked_ = false;
  Condition cond_;
};

template <typename F>
Awaitable<void> with_timeout(beast::tcp_stream& s, Seconds timeout, F&& f) {
  s.expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout));
  co_await f();
  s.expires_never();
}

Awaitable<tcp::resolver::results_type> resolve(const Url& u) {
  tcp::resolver resolver(co_await asio::this_coro::executor);
  std::exception_ptr error;
  tcp::resolver::results_type results;
  try {
    results = co_await resolver.async_resolve(u.host, u.port, asio::use_awaitable);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    throw ConnectionError("cannot resolve " + u.host + ": " + exception_message(error));
  }
  co_return results;
}

void set_sni(beast::ssl_stream<beast::tcp_stream>& s, const std::string& host) {
  if (!SSL_set_tlsext_host_name(s.native_handle(), host.c_str()))
    throw ConnectionError("cannot set TLS SNI for " + host);
  s.set_verify_callback(asio::ssl::host_name_verification(host));
}

bool carries_credential(const Headers& headers) {
  for (auto& [k, v] : headers) {
    std::string name = k;
    for (auto& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (name == "authorization" || name == "proxy-authorization" || name == "api-key" || name.ends_with("-api-key") ||
        name.ends_with("-key"))
      return true;
  }
  return false;
}

// shortcut: judged from the host's spelling, not its DNS answer; use a TLS URL for a private name that looks public.
bool is_local_host(const std::string& host) {
  if (host == "localhost" || host == "[::1]" || host == "::1" || host.ends_with(".localhost") || host.ends_with(".local"))
    return true;
  if (host.starts_with("127.") || host.starts_with("10.") || host.starts_with("192.168.")) return true;
  if (host.starts_with("172.")) {
    int second = std::atoi(host.c_str() + 4);
    if (second >= 16 && second <= 31) return true;
  }
  // A single label is a container or LAN name (compose service, NAS), never a public site.
  return host.find('.') == std::string::npos && host.find(':') == std::string::npos;
}

/// Keeps an API key off the open internet: a request that carries one must use TLS unless it stays on this
/// machine or network.
void require_tls_for_credentials(const Url& u, const Headers& headers) {
  if (!u.secure() && carries_credential(headers) && !is_local_host(u.host))
    throw InsecureUrlError("refusing to send credentials to " + u.host + " over " + u.scheme + "://; use https or wss");
}

template <typename Request>
void apply_headers(Request& req, const Url& u, const Headers& headers) {
  req.set(http::field::host, u.host);
  req.set(http::field::user_agent, "pipecat-cpp");
  for (auto& [k, v] : headers) req.set(k, v);
}

/// Connects a plain or TLS stream and runs `fn(stream)`. The deadline stays armed, so `fn` is bound by it too.
template <typename Fn>
Awaitable<void> with_http_stream(const Url& u, Seconds timeout, Fn fn) {
  auto ex = co_await asio::this_coro::executor;
  auto endpoints = co_await resolve(u);
  std::exception_ptr error;
  if (u.secure()) {
    beast::ssl_stream<beast::tcp_stream> stream(ex, detail::tls_context());
    set_sni(stream, u.host);
    try {
      beast::get_lowest_layer(stream).expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout));
      co_await beast::get_lowest_layer(stream).async_connect(endpoints, asio::use_awaitable);
      co_await stream.async_handshake(asio::ssl::stream_base::client, asio::use_awaitable);
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      if (is_cancellation(error)) std::rethrow_exception(error);
      throw ConnectionError("cannot connect to " + u.host + ": " + exception_message(error));
    }
    co_await fn(stream);
    beast::error_code ec;
    beast::get_lowest_layer(stream).socket().shutdown(tcp::socket::shutdown_both, ec);
  } else {
    beast::tcp_stream stream(ex);
    try {
      stream.expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout));
      co_await stream.async_connect(endpoints, asio::use_awaitable);
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      if (is_cancellation(error)) std::rethrow_exception(error);
      throw ConnectionError("cannot connect to " + u.host + ": " + exception_message(error));
    }
    co_await fn(stream);
    beast::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);
  }
}

http::request<http::string_body> make_request(const std::string& method, const Url& u, const Headers& headers,
                                              std::string body) {
  http::request<http::string_body> req{http::string_to_verb(method), u.target, 11};
  apply_headers(req, u, headers);
  if (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH") {
    req.body() = std::move(body);
    req.prepare_payload();
  }
  return req;
}

}  // namespace

namespace {

// shortcut: only the delta-seconds form of Retry-After; an HTTP date is ignored (the plain backoff applies).
std::optional<double> parse_retry_after(const Headers& headers) {
  for (auto& [k, v] : headers) {
    if (!boost::iequals(k, "retry-after")) continue;
    char* end = nullptr;
    double secs = std::strtod(v.c_str(), &end);
    if (end != v.c_str() && *end == '\0' && secs >= 0) return secs;
  }
  return std::nullopt;
}

// A server that asks for longer than this is not going to answer within a voice turn.
constexpr double MAX_RETRY_WAIT_SECS = 5.0;

bool is_retryable(const std::exception_ptr& e) {
  try {
    std::rethrow_exception(e);
  } catch (const HttpError& he) {
    auto s = he.status();
    if (he.retry_after_secs() && *he.retry_after_secs() > MAX_RETRY_WAIT_SECS) return false;
    return s == 429 || s == 500 || s == 502 || s == 503 || s == 504;
  } catch (const WebsocketClosed&) {
    return false;
  } catch (const ConnectionError&) {
    return true;
  } catch (...) {
    return false;
  }
}

/// Runs `attempt` again after a retryable failure, waiting 0.25 s, then 0.5 s, and so on. `may_retry` lets the
/// caller refuse once an attempt has had an effect it can't repeat.
template <typename Attempt, typename MayRetry>
auto with_retries(int retries, Attempt attempt, MayRetry may_retry) -> decltype(attempt()) {
  for (int n = 0;; ++n) {
    std::exception_ptr error;
    try {
      co_return co_await attempt();
    } catch (...) {
      error = std::current_exception();
    }
    if (n >= retries || is_cancellation(error) || !is_retryable(error) || !may_retry()) std::rethrow_exception(error);
    logger::warning("HTTP call failed ({}), retrying {}/{}", redact_secrets(exception_message(error)), n + 1, retries);
    double wait = 0.25 * (1 << n);
    try {
      std::rethrow_exception(error);
    } catch (const HttpError& he) {
      if (he.retry_after_secs()) wait = std::max(wait, *he.retry_after_secs());
    } catch (...) {
    }
    co_await sleep(Seconds(wait));
  }
}

}  // namespace

Awaitable<HttpResponse> HttpClient::request(std::string method, std::string url, Headers headers, std::string body,
                                            Seconds timeout, int retries) {
  co_return co_await with_retries(
      retries, [&] { return request_once(method, url, headers, body, timeout); }, [] { return true; });
}

Awaitable<HttpResponse> HttpClient::request_once(std::string method, std::string url, Headers headers, std::string body,
                                                 Seconds timeout) {
  auto u = parse_url(url);
  require_tls_for_credentials(u, headers);
  auto req = make_request(method, u, headers, std::move(body));
  HttpResponse out;
  co_await with_http_stream(u, timeout, [&](auto& stream) -> Awaitable<void> {
    co_await http::async_write(stream, req, asio::use_awaitable);
    beast::flat_buffer buffer;
    http::response<http::string_body> res;
    co_await http::async_read(stream, buffer, res, asio::use_awaitable);
    out.status = static_cast<int>(res.result_int());
    for (auto& f : res) out.headers.emplace_back(std::string(f.name_string()), std::string(f.value()));
    out.body = std::move(res.body());
  });
  if (out.status < 200 || out.status >= 300)
    throw HttpError(out.status, std::format("HTTP {} from {}: {}", out.status, u.host, out.body), out.body,
                    parse_retry_after(out.headers));
  co_return out;
}

Awaitable<int> HttpClient::stream(std::string method, std::string url, Headers headers, std::string body,
                                  std::function<Awaitable<void>(std::string_view)> on_data, Seconds connect_timeout,
                                  Seconds idle_timeout, int retries) {
  bool delivered = false;
  auto counted = [&](std::string_view data) -> Awaitable<void> {
    delivered = true;
    co_await on_data(data);
  };
  co_return co_await with_retries(
      retries, [&] { return stream_once(method, url, headers, body, counted, connect_timeout, idle_timeout); },
      [&] { return !delivered; });
}

Awaitable<int> HttpClient::stream_once(std::string method, std::string url, Headers headers, std::string body,
                                       std::function<Awaitable<void>(std::string_view)> on_data, Seconds connect_timeout,
                                       Seconds idle_timeout) {
  auto u = parse_url(url);
  require_tls_for_credentials(u, headers);
  auto req = make_request(method, u, headers, std::move(body));
  int status = 0;
  Headers response_headers;
  std::string error_body;
  co_await with_http_stream(u, connect_timeout, [&](auto& stream) -> Awaitable<void> {
    auto arm = [&] {
      beast::get_lowest_layer(stream).expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(idle_timeout));
    };
    arm();
    co_await http::async_write(stream, req, asio::use_awaitable);
    beast::flat_buffer buffer;
    http::response_parser<http::buffer_body> parser;
    parser.body_limit(boost::none);
    arm();
    co_await http::async_read_header(stream, buffer, parser, asio::use_awaitable);
    status = static_cast<int>(parser.get().result_int());
    for (auto& f : parser.get()) response_headers.emplace_back(std::string(f.name_string()), std::string(f.value()));
    char chunk[8192];
    while (!parser.is_done()) {
      parser.get().body().data = chunk;
      parser.get().body().size = sizeof(chunk);
      beast::error_code ec;
      arm();
      co_await http::async_read(stream, buffer, parser, asio::redirect_error(asio::use_awaitable, ec));
      if (ec && ec != http::error::need_buffer) throw boost::system::system_error(ec);
      std::string_view data(chunk, sizeof(chunk) - parser.get().body().size);
      if (data.empty()) continue;
      if (status >= 200 && status < 300) {
        co_await on_data(data);
      } else {
        error_body.append(data.substr(0, 64 * 1024 - error_body.size()));
      }
    }
  });
  if (status < 200 || status >= 300) throw HttpError(status, std::format("HTTP {} from {}: {}", status, u.host, error_body), error_body,
                                                             parse_retry_after(response_headers));
  co_return status;
}

std::vector<SSEParser::Event> SSEParser::feed(std::string_view chunk) {
  std::vector<Event> events;
  buffer_.append(chunk);
  size_t pos;
  while ((pos = buffer_.find('\n')) != std::string::npos) {
    std::string line = buffer_.substr(0, pos);
    buffer_.erase(0, pos + 1);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) {
      if (!current_.data.empty() || !current_.event.empty()) events.push_back(std::exchange(current_, {}));
      continue;
    }
    if (line[0] == ':') continue;
    auto colon = line.find(':');
    std::string field = line.substr(0, colon);
    std::string value = colon == std::string::npos ? "" : line.substr(colon + 1);
    if (!value.empty() && value[0] == ' ') value.erase(0, 1);
    if (field == "data") {
      if (!current_.data.empty()) current_.data += "\n";
      current_.data += value;
    } else if (field == "event") {
      current_.event = value;
    }
  }
  return events;
}

namespace {

template <typename Stream>
class WebsocketClientImpl : public WebsocketClient {
 public:
  template <typename... Args>
  explicit WebsocketClientImpl(Args&&... args) : ws_(std::forward<Args>(args)...) {}

  websocket::stream<Stream>& ws() { return ws_; }

  Awaitable<void> send_text(std::string text) override {
    co_await write_lock_.lock();
    std::exception_ptr error;
    try {
      ws_.text(true);
      co_await ws_.async_write(asio::buffer(text), asio::use_awaitable);
    } catch (...) {
      error = std::current_exception();
    }
    write_lock_.unlock();
    if (error) rethrow(error, co_await task_cancelled());
  }

  Awaitable<void> send_binary(std::string data) override {
    co_await write_lock_.lock();
    std::exception_ptr error;
    try {
      ws_.binary(true);
      co_await ws_.async_write(asio::buffer(data), asio::use_awaitable);
    } catch (...) {
      error = std::current_exception();
    }
    write_lock_.unlock();
    if (error) rethrow(error, co_await task_cancelled());
  }

  Awaitable<WebsocketMessage> receive() override {
    beast::flat_buffer buffer;
    std::exception_ptr error;
    try {
      co_await ws_.async_read(buffer, asio::use_awaitable);
    } catch (...) {
      error = std::current_exception();
    }
    if (error) rethrow(error, co_await task_cancelled());
    co_return WebsocketMessage{!ws_.got_text(), beast::buffers_to_string(buffer.data())};
  }

  Awaitable<void> close() override {
    if (!is_open()) co_return;
    beast::error_code ec;
    co_await write_lock_.lock();
    co_await ws_.async_close(websocket::close_code::normal, asio::redirect_error(asio::use_awaitable, ec));
    write_lock_.unlock();
  }

  void abort() override {
    aborted_ = true;
    beast::error_code ec;
    beast::get_lowest_layer(ws_).socket().close(ec);
  }

  bool is_open() const override { return !aborted_ && ws_.is_open(); }

 private:
  static Awaitable<bool> task_cancelled() {
    asio::cancellation_state state = co_await asio::this_coro::cancellation_state;
    co_return state.cancelled() != asio::cancellation_type::none;
  }

  // An abort surfaces as operation_aborted, which callers would read as their own cancellation. So does a
  // failure of the other direction: when a write fails, Beast cancels the pending read, and the reverse.
  [[noreturn]] void rethrow(std::exception_ptr e, bool was_cancelled) {
    if (aborted_) throw ConnectionError("WebSocket connection aborted");
    try {
      std::rethrow_exception(e);
    } catch (const boost::system::system_error& se) {
      if (se.code() == websocket::error::closed) throw WebsocketClosed("WebSocket closed by the peer");
      if (se.code() == asio::error::operation_aborted && !was_cancelled)
        throw ConnectionError("WebSocket connection failed");
      throw;
    }
  }

  websocket::stream<Stream> ws_;
  AsyncMutex write_lock_;
  bool aborted_ = false;
};

template <typename Ws>
Awaitable<void> ws_handshake(Ws& ws, const Url& u, const Headers& headers) {
  ws.set_option(websocket::stream_base::decorator([headers](websocket::request_type& req) {
    req.set(http::field::user_agent, "pipecat-cpp");
    for (auto& [k, v] : headers) req.set(k, v);
  }));
  ws.set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
  websocket::response_type res;
  beast::error_code ec;
  co_await ws.async_handshake(res, u.host, u.target, asio::redirect_error(asio::use_awaitable, ec));
  if (ec) {
    int status = static_cast<int>(res.result_int());
    if (status >= 400) throw HttpError(status, std::format("WebSocket handshake to {} refused ({}): {}", u.host, status, res.body()));
    throw ConnectionError("WebSocket handshake to " + u.host + " failed: " + ec.message());
  }
}

}  // namespace

Awaitable<std::unique_ptr<WebsocketClient>> WebsocketClient::accept(asio::ip::tcp::socket socket) {
  auto client = std::make_unique<WebsocketClientImpl<beast::tcp_stream>>(std::move(socket));
  client->ws().set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
  beast::error_code ec;
  co_await client->ws().async_accept(asio::redirect_error(asio::use_awaitable, ec));
  if (ec) throw ConnectionError("WebSocket handshake failed: " + ec.message());
  co_return client;
}

Awaitable<std::unique_ptr<WebsocketClient>> WebsocketClient::connect(std::string url, Headers headers, Seconds timeout) {
  auto u = parse_url(url);
  require_tls_for_credentials(u, headers);
  auto ex = co_await asio::this_coro::executor;
  auto endpoints = co_await resolve(u);
  auto dur = std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout);
  std::exception_ptr error;

  if (u.secure()) {
    auto client = std::make_unique<WebsocketClientImpl<beast::ssl_stream<beast::tcp_stream>>>(ex, detail::tls_context());
    auto& ws = client->ws();
    set_sni(ws.next_layer(), u.host);
    try {
      beast::get_lowest_layer(ws).expires_after(dur);
      co_await beast::get_lowest_layer(ws).async_connect(endpoints, asio::use_awaitable);
      co_await ws.next_layer().async_handshake(asio::ssl::stream_base::client, asio::use_awaitable);
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      if (is_cancellation(error)) std::rethrow_exception(error);
      throw ConnectionError("cannot connect to " + u.host + ": " + exception_message(error));
    }
    beast::get_lowest_layer(ws).expires_never();
    co_await ws_handshake(ws, u, headers);
    co_return client;
  }

  auto client = std::make_unique<WebsocketClientImpl<beast::tcp_stream>>(ex);
  auto& ws = client->ws();
  try {
    beast::get_lowest_layer(ws).expires_after(dur);
    co_await beast::get_lowest_layer(ws).async_connect(endpoints, asio::use_awaitable);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    throw ConnectionError("cannot connect to " + u.host + ": " + exception_message(error));
  }
  beast::get_lowest_layer(ws).expires_never();
  co_await ws_handshake(ws, u, headers);
  co_return client;
}

}  // namespace pipecat
