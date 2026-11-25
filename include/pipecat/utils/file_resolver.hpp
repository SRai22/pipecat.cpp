// Fetching the bytes behind file URLs in an LLM context, for providers that cannot fetch them themselves.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Who can safely reach a URL's host.
enum class UrlReachability {
  /// Publicly routable: safe to hand to a third party to fetch itself.
  Public,
  /// Within a trusted private network: safe for this server to fetch, but not to hand to a third party.
  Allowed,
  /// Loopback, link-local (including the cloud metadata range), private or unique-local addresses outside the
  /// trusted networks, or a host that does not resolve: nobody should fetch it.
  Blocked
};

/// A file URL could not be resolved to bytes.
class FileResolverError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct FileResolverOptions {
  /// CIDR ranges this server is trusted to fetch from, besides the public internet. When unset, the
  /// `PIPECAT_ALLOWED_FILE_URL_NETWORKS` environment variable (comma-separated) is used.
  std::optional<std::vector<std::string>> allowed_url_networks;
  size_t max_fetch_bytes = 50 * 1024 * 1024;
  /// Limit for a whole `http(s)` fetch.
  Seconds fetch_timeout = Seconds(30);
  /// Loads the bytes of a URL of any other scheme than data, http and https, such as the `pipecat:<id>` URLs of an
  /// upload store. It throws when it does not know the URL. Without it such URLs cannot be resolved.
  std::function<Awaitable<std::string>(const std::string& url)> load_stored_file;
};

/// Fetches and caches the bytes behind file URLs a provider cannot fetch itself:
/// - `data:` URLs are decoded.
/// - `http(s)` URLs are fetched, but only when the host resolves to public addresses or to the trusted networks, so
///   a client-supplied URL cannot point this server at private address space. Redirects are refused, not followed.
/// - Anything else goes to `load_stored_file`.
///
/// Each URL is fetched once and served from the cache afterwards, on the assumption that a URL names one immutable
/// piece of content; `forget` drops one. Scope a resolver to one session. The host is resolved once, ahead of the
/// connection, so a host that answers differently the second time (DNS rebinding) is not caught.
class FileResolver {
 public:
  explicit FileResolver(FileResolverOptions options = {});

  const std::string* cached_bytes(const std::string& url) const;
  /// The `data:` form of a fetched URL; a `data:` URL is its own.
  std::optional<std::string> cached_data_url(const std::string& url) const;
  std::optional<UrlReachability> cached_reachability(const std::string& url) const;
  /// Drops everything cached for `url`, forcing a new fetch.
  void forget(const std::string& url);

  /// Classifies an `http(s)` URL once, then remembers the verdict.
  Awaitable<UrlReachability> classify(const std::string& url);
  /// The bytes behind `url`. Throws FileResolverError when refused, too large, unfetchable or of an unknown scheme.
  Awaitable<std::string> fetch(const std::string& url);
  /// The `data:` form of `url`'s bytes, encoded once.
  Awaitable<std::string> ensure_data_url(const std::string& url, const std::string& mime_type);

 private:
  Awaitable<std::string> fetch_uncached(const std::string& url);
  Awaitable<std::string> fetch_http(const std::string& url);

  FileResolverOptions options_;
  std::vector<std::pair<std::vector<unsigned char>, int>> allowed_networks_;
  std::map<std::string, std::string> bytes_;
  std::map<std::string, std::string> data_urls_;
  std::map<std::string, UrlReachability> reachability_;
};

}  // namespace pipecat
