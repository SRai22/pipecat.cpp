#include "pipecat/utils/errors.hpp"

#include <boost/json.hpp>
#include <boost/system/system_error.hpp>

#include "pipecat/utils/asyncio.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

bool is_permanent(ErrorCategory c) {
  return c == ErrorCategory::Authentication || c == ErrorCategory::Authorization ||
         c == ErrorCategory::InvalidRequest;
}

const char* to_string(ErrorCategory c) {
  switch (c) {
    case ErrorCategory::Authentication: return "authentication";
    case ErrorCategory::Authorization: return "authorization";
    case ErrorCategory::InvalidRequest: return "invalid_request";
    case ErrorCategory::RateLimit: return "rate_limit";
    case ErrorCategory::Quota: return "quota";
    case ErrorCategory::Connectivity: return "connectivity";
    case ErrorCategory::Server: return "server";
    case ErrorCategory::Application: return "application";
    case ErrorCategory::ContentFiltered: return "content_filtered";
    default: return "unknown";
  }
}

ErrorCategory classify_http_status_code(int s) {
  switch (s) {
    case 400:
    case 404:
    case 422: return ErrorCategory::InvalidRequest;
    case 401: return ErrorCategory::Authentication;
    case 402: return ErrorCategory::Quota;
    case 403: return ErrorCategory::Authorization;
    case 429: return ErrorCategory::RateLimit;
    default: return s >= 500 && s < 600 ? ErrorCategory::Server : ErrorCategory::Unknown;
  }
}

std::optional<int> extract_http_status_code(const std::exception_ptr& e) {
  if (!e) return std::nullopt;
  try {
    std::rethrow_exception(e);
  } catch (const HttpError& he) {
    return he.status();
  } catch (...) {
    return std::nullopt;
  }
}

namespace {
// A content filter (Azure OpenAI's, or an OpenAI-compatible moderation proxy's) rejects with an HTTP 400
// whose error code is "content_filter", which says nothing about the request being malformed.
bool is_content_filter_rejection(const HttpError& e) {
  if (e.status() != 400) return false;
  boost::system::error_code ec;
  auto body = boost::json::parse(e.body(), ec);
  if (ec || !body.is_object()) return false;
  auto* error = body.as_object().if_contains("error");
  if (!error || !error->is_object()) return false;
  auto* code = error->as_object().if_contains("code");
  return code && code->is_string() && code->as_string() == "content_filter";
}
}  // namespace

ErrorCategory classify_http_exception(const std::exception_ptr& e) {
  if (e) {
    try {
      std::rethrow_exception(e);
    } catch (const HttpError& he) {
      if (is_content_filter_rejection(he)) return ErrorCategory::ContentFiltered;
    } catch (const InsecureUrlError&) {
      return ErrorCategory::InvalidRequest;
    } catch (...) {
    }
  }
  if (auto code = extract_http_status_code(e)) return classify_http_status_code(*code);
  if (!e) return ErrorCategory::Unknown;
  try {
    std::rethrow_exception(e);
  } catch (const ConnectionError&) {
    return ErrorCategory::Connectivity;
  } catch (const TimeoutError&) {
    return ErrorCategory::Connectivity;
  } catch (const boost::system::system_error& se) {
    // Socket-level failures (refused, reset, unreachable, DNS) mean the service could not be reached.
    return se.code() == asio::error::operation_aborted ? ErrorCategory::Unknown : ErrorCategory::Connectivity;
  } catch (...) {
    return ErrorCategory::Unknown;
  }
}

}  // namespace pipecat
