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
};

/// Whether the failure keeps recurring until credentials or settings change.
bool is_permanent(ErrorCategory category);
const char* to_string(ErrorCategory category);

/// An HTTP (or websocket handshake) failure carrying the provider's status code.
class HttpError : public std::runtime_error {
 public:
  HttpError(int status, const std::string& message) : std::runtime_error(message), status_(status) {}
  int status() const { return status_; }

 private:
  int status_;
};

/// The service could not be reached.
class ConnectionError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

ErrorCategory classify_http_status_code(int status_code);
std::optional<int> extract_http_status_code(const std::exception_ptr& e);
ErrorCategory classify_http_exception(const std::exception_ptr& e);

}  // namespace pipecat
