#include <boost/test/unit_test.hpp>

#include "pipecat/services/anthropic/llm.hpp"
#include "pipecat/services/google/llm.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/file_resolver.hpp"

using namespace pipecat;

namespace {

/// Options that trust the loopback mock server.
FileResolverOptions trusting_loopback() {
  FileResolverOptions options;
  options.allowed_url_networks.emplace();
  options.allowed_url_networks->push_back("127.0.0.0/8");
  return options;
}

/// The FileResolverError a fetch ends in, or "" if it succeeded.
Awaitable<std::string> fetch_error(FileResolver& resolver, std::string url) {
  std::string out;
  try {
    co_await resolver.fetch(url);
  } catch (const FileResolverError& e) {
    out = e.what();
  }
  co_return out;
}

bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

/// A user message holding one PDF by URL.
LLMContext pdf_context(const std::string& url) {
  LLMContext context;
  context.add_message(LLMContext::create_file_message("url", "application/pdf", url, std::string("a.pdf")));
  return context;
}

/// Serves "hello" at every path but the provider's, which gets `reply`.
MockHttpServer::Handler provider(std::string reply) {
  return [reply](const MockHttpRequest& request) {
    MockHttpResponse r;
    r.body = request.method == "GET" ? "hello" : reply;
    return r;
  };
}

/// Runs one inference over a PDF only this server can reach and returns the body the provider got.
template <typename Service, typename Options>
Awaitable<std::string> request_for_private_pdf(std::string reply) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpServer server(ex, provider(reply));
  Options options;
  options.api_key = "key";
  options.base_url = server.url("/v1");
  options.llm.file_resolver = std::make_shared<FileResolver>(trusting_loopback());
  Service llm(options);
  auto context = pdf_context(server.url("/a.pdf"));
  co_await llm.run_inference(context);
  // The caller's context keeps the URL.
  BOOST_TEST(context.messages()[0].at("content").as_array()[0].at("type").as_string() == "file_url");
  co_return server.requests().back().body;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(file_resolver)

BOOST_AUTO_TEST_CASE(openai_sends_an_unreadable_pdf_url_inline) {
  auto body = run_sync(request_for_private_pdf<OpenAILLMService, OpenAILLMOptions>(
      R"({"choices":[{"message":{"content":"ok"}}]})"));
  BOOST_TEST(contains(body, "aGVsbG8="));
  BOOST_TEST(!contains(body, "/a.pdf\""));
}

BOOST_AUTO_TEST_CASE(anthropic_inlines_a_url_its_servers_cannot_reach) {
  auto body = run_sync(request_for_private_pdf<AnthropicLLMService, AnthropicLLMOptions>(
      R"({"content":[{"type":"text","text":"ok"}]})"));
  BOOST_TEST(contains(body, "aGVsbG8="));
  BOOST_TEST(contains(body, "\"base64\""));
}

BOOST_AUTO_TEST_CASE(gemini_sends_an_unreadable_url_inline) {
  auto body = run_sync(request_for_private_pdf<GeminiLLMService, GeminiLLMOptions>(R"({"candidates":[]})"));
  BOOST_TEST(contains(body, "inlineData"));
  BOOST_TEST(contains(body, "aGVsbG8="));
}

BOOST_AUTO_TEST_CASE(public_urls_a_provider_reads_are_passed_on_and_blocked_ones_fail) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    MockHttpServer server(ex, provider(R"({"content":[{"type":"text","text":"ok"}]})"));
    AnthropicLLMOptions options;
    options.api_key = "key";
    options.base_url = server.url("/v1");
    AnthropicLLMService llm(options);  // the default resolver trusts public addresses only

    auto open = pdf_context("http://8.8.8.8/a.pdf");
    co_await llm.run_inference(open);
    BOOST_TEST(contains(server.requests().back().body, "http://8.8.8.8/a.pdf"));

    auto hidden = pdf_context(server.url("/a.pdf"));
    bool refused = false;
    try {
      co_await llm.run_inference(hidden);
    } catch (const FileResolverError&) {
      refused = true;
    }
    BOOST_TEST(refused);
    BOOST_TEST(server.requests().size() == 1u);
  }());
}

BOOST_AUTO_TEST_CASE(gemini_files_api_urls_are_recognised_by_host) {
  GeminiLLMAdapter adapter;
  BOOST_TEST(adapter.supports_file_url("https://generativelanguage.googleapis.com/v1beta/files/a", "application/pdf"));
  BOOST_TEST(!adapter.supports_file_url("https://evil.example?x.googleapis.com", "application/pdf"));
  BOOST_TEST(!adapter.supports_file_url("http://storage.googleapis.com/a", "application/pdf"));
}

BOOST_AUTO_TEST_CASE(classifies_addresses) {
  run_sync([]() -> Awaitable<void> {
    FileResolverOptions options;
    options.allowed_url_networks.emplace();
    options.allowed_url_networks->push_back("10.1.0.0/16");
    FileResolver resolver(options);

    std::vector<std::pair<std::string, UrlReachability>> cases;
    cases.emplace_back("http://8.8.8.8/a", UrlReachability::Public);
    cases.emplace_back("http://10.1.2.3/a", UrlReachability::Allowed);
    cases.emplace_back("http://10.2.0.1/a", UrlReachability::Blocked);
    cases.emplace_back("http://127.0.0.1:80/a", UrlReachability::Blocked);
    cases.emplace_back("http://169.254.169.254/latest", UrlReachability::Blocked);
    cases.emplace_back("http://user@192.168.0.1/a", UrlReachability::Blocked);
    cases.emplace_back("http://[2606:4700:4700::1111]", UrlReachability::Public);
    cases.emplace_back("http://[::1]", UrlReachability::Blocked);
    cases.emplace_back("http://[::127.0.0.1]", UrlReachability::Blocked);
    cases.emplace_back("http://[::ffff:127.0.0.1]", UrlReachability::Blocked);
    cases.emplace_back("http://[2002:7f00:1::]", UrlReachability::Blocked);
    cases.emplace_back("http://[fd00::1]", UrlReachability::Blocked);
    cases.emplace_back("not a url", UrlReachability::Blocked);
    for (auto& [url, expected] : cases) {
      auto got = co_await resolver.classify(url);
      BOOST_TEST_CONTEXT(url) BOOST_TEST((got == expected));
    }
  }());
}

BOOST_AUTO_TEST_CASE(fetches_once_and_caches) {
  run_sync([]() -> Awaitable<void> {
    MockHttpResponse canned;
    canned.body = "hello";
    MockHttpServer server(co_await asio::this_coro::executor, canned);
    FileResolver resolver(trusting_loopback());
    auto url = server.url("/f.txt");

    BOOST_TEST(!resolver.cached_bytes(url));
    BOOST_TEST(co_await resolver.fetch(url) == "hello");
    BOOST_TEST(co_await resolver.ensure_data_url(url, "text/plain") == "data:text/plain;base64,aGVsbG8=");
    BOOST_TEST(server.requests().size() == 1u);
    BOOST_TEST(resolver.cached_data_url(url).value_or("") == "data:text/plain;base64,aGVsbG8=");

    resolver.forget(url);
    BOOST_TEST(!resolver.cached_bytes(url));
    BOOST_TEST(co_await resolver.fetch(url) == "hello");
    BOOST_TEST(server.requests().size() == 2u);
  }());
}

BOOST_AUTO_TEST_CASE(refuses_bad_responses) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    MockHttpServer server(ex, [](const MockHttpRequest& request) {
      MockHttpResponse r;
      r.body = "0123456789";
      if (request.target == "/redirect") {
        r.status = 302;
        r.headers.emplace_back("Location", "http://169.254.169.254/");
      }
      if (request.target == "/missing") r.status = 404;
      if (request.target == "/slow") r.delay_secs = 0.6;
      return r;
    });
    auto options = trusting_loopback();
    options.max_fetch_bytes = 4;
    FileResolver small(options);
    BOOST_TEST(contains(co_await fetch_error(small, server.url("/big")), "byte limit"));
    BOOST_TEST(!small.cached_bytes(server.url("/big")));

    options = trusting_loopback();
    options.fetch_timeout = Seconds(0.2);
    FileResolver resolver(options);
    BOOST_TEST(contains(co_await fetch_error(resolver, server.url("/redirect")), "redirect"));
    BOOST_TEST(contains(co_await fetch_error(resolver, server.url("/missing")), "404"));
    BOOST_TEST(contains(co_await fetch_error(resolver, server.url("/slow")), "timeout"));
    BOOST_TEST(contains(co_await fetch_error(resolver, server.url("/a\r\nX: y")), "control characters"));
    co_await sleep(Seconds(0.6));  // let the slow handler finish

    FileResolverOptions strict;
    strict.allowed_url_networks.emplace();
    FileResolver blocked(strict);
    auto before = server.requests().size();
    BOOST_TEST(contains(co_await fetch_error(blocked, server.url("/ok")), "unreachable"));
    BOOST_TEST(server.requests().size() == before);
  }());
}

BOOST_AUTO_TEST_CASE(data_and_stored_urls) {
  run_sync([]() -> Awaitable<void> {
    FileResolver plain;
    std::string data_url = "data:text/plain;base64,aGVsbG8=";
    BOOST_TEST(co_await plain.fetch(data_url) == "hello");
    BOOST_TEST(co_await plain.ensure_data_url(data_url, "x/y") == data_url);
    BOOST_TEST(contains(co_await fetch_error(plain, "data:text/plain,hello"), "Malformed"));
    BOOST_TEST(contains(co_await fetch_error(plain, "pipecat:abc"), "load_stored_file"));

    FileResolverOptions options;
    options.load_stored_file = [](const std::string& url) -> Awaitable<std::string> {
      if (url != "pipecat:abc") throw std::runtime_error("unknown id");
      co_return "stored";
    };
    FileResolver resolver(options);
    BOOST_TEST(co_await resolver.fetch("pipecat:abc") == "stored");
    BOOST_TEST(contains(co_await fetch_error(resolver, "pipecat:nope"), "unknown id"));
  }());
}

BOOST_AUTO_TEST_SUITE_END()
