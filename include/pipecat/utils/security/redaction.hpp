// Masks credentials in text bound for logs and error reports.
#pragma once

#include <string>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr const char* kRedacted = "[REDACTED]";

/// Masks the credentials `text` quotes and keeps the rest, so a message still says what went wrong. It masks
/// the value of a `name=value` / `name: value` pair whose name marks a credential (`api_key`, `Authorization`,
/// `apiKey`...; an exception class name before its message is not one), a URL's password, and tokens
/// recognizable by format alone (provider key prefixes, AWS access key IDs, JWTs, PEM private keys).
/// Redacting twice reads the same as redacting once.
std::string redact_secrets(const std::string& text);

}  // namespace pipecat
