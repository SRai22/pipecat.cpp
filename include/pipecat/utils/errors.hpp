// Provider-agnostic classification of why an operation failed.
#pragma once

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Why an operation failed, independent of the provider that failed it.
enum class ErrorCategory {
  Unknown,
  Authentication,
  Authorization,
  InvalidRequest,
  RateLimit,
  Quota,
  Connectivity,
  Server,
  Application,
  /// The provider's content policy rejected the request's content: about that content, not the
  /// service's health, but no response is coming for the request.
  ContentFiltered,
};

/// Whether the failure keeps recurring until credentials or settings change.
bool is_permanent(ErrorCategory category);
const char* to_string(ErrorCategory category);

/// An HTTP (or websocket handshake) failure carrying the provider's status code.
class HttpError : public std::runtime_error {
 public:
  HttpError(int status, const std::string& message, std::string body = {}, std::optional<double> retry_after_secs = {})
      : std::runtime_error(message), status_(status), body_(std::move(body)), retry_after_(retry_after_secs) {}
  int status() const { return status_; }
  /// The response body, when the throwing site kept it.
  const std::string& body() const { return body_; }
  /// Seconds the server's `Retry-After` header asked the client to wait, if it sent one.
  std::optional<double> retry_after_secs() const { return retry_after_; }

 private:
  int status_;
  std::string body_;
  std::optional<double> retry_after_;
};

/// The service could not be reached.
class ConnectionError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/// A request that carries an API key was aimed at a non-TLS URL on a public host. Never retried.
class InsecureUrlError : public std::invalid_argument {
 public:
  using std::invalid_argument::invalid_argument;
};

/// The peer closed the WebSocket with a normal close handshake.
class WebsocketClosed : public ConnectionError {
 public:
  using ConnectionError::ConnectionError;
};

ErrorCategory classify_http_status_code(int status_code);
std::optional<int> extract_http_status_code(const std::exception_ptr& e);
ErrorCategory classify_http_exception(const std::exception_ptr& e);

}  // namespace pipecat
