#include "pipecat/utils/file_resolver.hpp"

#include <algorithm>
#include <cstdlib>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>

#include "pipecat/utils/errors.hpp"
#include "pipecat/utils/network.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

using Bytes = std::vector<unsigned char>;

/// The address as 4 or 16 bytes, with an IPv4-mapped IPv6 address reduced to its IPv4 form.
Bytes address_bytes(const asio::ip::address& a) {
  if (a.is_v4()) {
    auto b = a.to_v4().to_bytes();
    return {b.begin(), b.end()};
  }
  auto v6 = a.to_v6();
  if (v6.is_v4_mapped()) {
    auto b = asio::ip::make_address_v4(asio::ip::v4_mapped, v6).to_bytes();
    return {b.begin(), b.end()};
  }
  auto b = v6.to_bytes();
  return {b.begin(), b.end()};
}

/// Whether the first `prefix` bits of `address` equal those of `net`.
bool in_network(const Bytes& address, const Bytes& net, int prefix) {
  if (address.size() != net.size()) return false;
  for (int bit = 0; bit < prefix; bit += 8) {
    int bits = std::min(8, prefix - bit);
    unsigned char mask = static_cast<unsigned char>(0xFF << (8 - bits));
    if ((address[bit / 8] & mask) != (net[bit / 8] & mask)) return false;
  }
  return true;
}

/// Whether the address is publicly routable: none of the special-purpose ranges.
bool is_global(const Bytes& a) {
  struct Range {
    Bytes net;
    int prefix;
  };
  static const std::vector<Range> v4 = {
      {{0, 0, 0, 0}, 8},       {{10, 0, 0, 0}, 8},     {{100, 64, 0, 0}, 10},   {{127, 0, 0, 0}, 8},
      {{169, 254, 0, 0}, 16},  {{172, 16, 0, 0}, 12},  {{192, 0, 0, 0}, 24},    {{192, 0, 2, 0}, 24},
      {{192, 168, 0, 0}, 16},  {{198, 18, 0, 0}, 15},  {{198, 51, 100, 0}, 24}, {{203, 0, 113, 0}, 24},
      {{224, 0, 0, 0}, 4},     {{240, 0, 0, 0}, 4}};
  // IPv6 is an allow-list: only global unicast (2000::/3), less the parts of it that are special or embed an IPv4
  // address. That leaves out loopback, unique and link local, multicast, v4-compatible and NAT64 addresses.
  static const std::vector<Range> v6 = {{{0x20, 0x01}, 23},              // IETF assignments, Teredo
                                        {{0x20, 0x01, 0x0d, 0xb8}, 32},  // documentation
                                        {{0x20, 0x02}, 16},              // 6to4
                                        {{0x3f, 0xff}, 20}};             // documentation
  if (a.size() == 16 && (a[0] & 0xE0) != 0x20) return false;
  for (auto& r : a.size() == 4 ? v4 : v6) {
    Bytes net = r.net;
    net.resize(a.size(), 0);
    if (in_network(a, net, r.prefix)) return false;
  }
  return true;
}

std::pair<Bytes, int> parse_cidr(const std::string& cidr) {
  auto slash = cidr.find('/');
  auto address = asio::ip::make_address(trim(cidr.substr(0, slash)));
  auto bytes = address_bytes(address);
  int prefix = slash == std::string::npos ? static_cast<int>(bytes.size() * 8) : std::stoi(cidr.substr(slash + 1));
  if (prefix < 0 || prefix > static_cast<int>(bytes.size() * 8)) throw std::invalid_argument("bad CIDR " + cidr);
  return {bytes, prefix};
}

}  // namespace

FileResolver::FileResolver(FileResolverOptions options) : options_(std::move(options)) {
  std::vector<std::string> networks;
  if (options_.allowed_url_networks) {
    networks = *options_.allowed_url_networks;
  } else if (const char* env = std::getenv("PIPECAT_ALLOWED_FILE_URL_NETWORKS")) {
    std::string item;
    for (char c : std::string(env) + ",") {
      if (c == ',') {
        if (!trim(item).empty()) networks.push_back(trim(item));
        item.clear();
      } else {
        item += c;
      }
    }
  }
  for (auto& n : networks) allowed_networks_.push_back(parse_cidr(n));
}

const std::string* FileResolver::cached_bytes(const std::string& url) const {
  auto it = bytes_.find(url);
  return it == bytes_.end() ? nullptr : &it->second;
}

std::optional<std::string> FileResolver::cached_data_url(const std::string& url) const {
  if (starts_with(url, "data:")) return url;
  auto it = data_urls_.find(url);
  if (it == data_urls_.end()) return std::nullopt;
  return it->second;
}

std::optional<UrlReachability> FileResolver::cached_reachability(const std::string& url) const {
  auto it = reachability_.find(url);
  if (it == reachability_.end()) return std::nullopt;
  return it->second;
}

void FileResolver::forget(const std::string& url) {
  bytes_.erase(url);
  data_urls_.erase(url);
  reachability_.erase(url);
}

Awaitable<UrlReachability> FileResolver::classify(const std::string& url) {
  if (auto cached = cached_reachability(url)) co_return *cached;

  std::string host;
  try {
    host = parse_url(url).host;
  } catch (const std::exception&) {
  }
  if (!host.empty() && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);

  auto verdict = UrlReachability::Blocked;
  if (!host.empty()) {
    std::vector<Bytes> addresses;
    bool failed = false;
    try {
      auto ex = co_await asio::this_coro::executor;
      asio::ip::tcp::resolver resolver(ex);
      auto results = co_await resolver.async_resolve(host, "", asio::use_awaitable);
      for (auto& r : results) addresses.push_back(address_bytes(r.endpoint().address()));
    } catch (const boost::system::system_error& e) {
      if (e.code() == asio::error::operation_aborted) throw;
      failed = true;
    }
    if (!failed && !addresses.empty()) {
      bool all_global = std::all_of(addresses.begin(), addresses.end(), is_global);
      bool all_allowed = std::all_of(addresses.begin(), addresses.end(), [&](const Bytes& a) {
        return is_global(a) || std::any_of(allowed_networks_.begin(), allowed_networks_.end(),
                                           [&](auto& n) { return in_network(a, n.first, n.second); });
      });
      verdict = all_global ? UrlReachability::Public : all_allowed ? UrlReachability::Allowed : UrlReachability::Blocked;
    }
  }
  reachability_[url] = verdict;
  co_return verdict;
}

Awaitable<std::string> FileResolver::fetch(const std::string& url) {
  if (auto* cached = cached_bytes(url)) co_return *cached;
  auto data = co_await fetch_uncached(url);
  bytes_[url] = data;
  co_return data;
}

Awaitable<std::string> FileResolver::ensure_data_url(const std::string& url, const std::string& mime_type) {
  if (starts_with(url, "data:")) co_return url;
  if (auto cached = cached_data_url(url)) co_return *cached;
  auto data = co_await fetch(url);
  auto data_url = "data:" + mime_type + ";base64," + base64_encode(data);
  data_urls_[url] = data_url;
  co_return data_url;
}

Awaitable<std::string> FileResolver::fetch_uncached(const std::string& url) {
  if (starts_with(url, "data:")) {
    auto marker = url.find("base64,");
    if (marker == std::string::npos) throw FileResolverError("Malformed data URL: " + url.substr(0, 40));
    co_return base64_decode(std::string_view(url).substr(marker + 7));
  }
  if (starts_with(url, "http://") || starts_with(url, "https://")) co_return co_await fetch_http(url);
  if (options_.load_stored_file) {
    std::string data;
    std::exception_ptr failure;
    try {
      data = co_await options_.load_stored_file(url);
    } catch (...) {
      failure = std::current_exception();
    }
    if (failure) {
      if (is_cancellation(failure)) std::rethrow_exception(failure);
      throw FileResolverError("File not found in storage: " + url + " (" + exception_message(failure) + ")");
    }
    co_return data;
  }
  throw FileResolverError("No way to resolve file URL " + url +
                          ": give the FileResolver a load_stored_file that understands it.");
}

Awaitable<std::string> FileResolver::fetch_http(const std::string& url) {
  if (std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; }))
    throw FileResolverError("Refusing to fetch URL containing spaces or control characters");
  if (co_await classify(url) == UrlReachability::Blocked)
    throw FileResolverError("Refusing to fetch unreachable URL: " + url);
  std::string body;
  // Named, not passed as temporaries: GCC 13 crashes on those as coroutine arguments.
  std::function<Awaitable<void>(std::string_view)> on_data = [&](std::string_view data) -> Awaitable<void> {
    if (body.size() + data.size() > options_.max_fetch_bytes)
      throw FileResolverError("File at URL exceeds " + std::to_string(options_.max_fetch_bytes) + " byte limit");
    body.append(data);
    co_return;
  };
  Headers headers;
  std::exception_ptr failure;
  try {
    co_await wait_for(HttpClient::stream("GET", url, headers, {}, on_data, options_.fetch_timeout),
                      options_.fetch_timeout);
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure) {
    if (is_cancellation(failure)) std::rethrow_exception(failure);
    try {
      std::rethrow_exception(failure);
    } catch (const FileResolverError&) {
      throw;
    } catch (const HttpError& e) {
      // Redirects are not followed: re-checking the host on every hop is more than this needs, and a redirect
      // into private address space is what the classification above rules out.
      if (e.status() >= 300 && e.status() < 400) throw FileResolverError("Refusing to follow redirect fetching file from URL: " + url);
      throw FileResolverError("Failed to fetch file from URL " + url + ": " + e.what());
    } catch (const std::exception& e) {
      throw FileResolverError("Failed to fetch file from URL " + url + ": " + e.what());
    }
  }
  co_return body;
}

}  // namespace pipecat
