#include <boost/test/unit_test.hpp>

#include <chrono>

#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/logger.hpp"
#include "pipecat/utils/network.hpp"

using namespace pipecat;

BOOST_AUTO_TEST_SUITE(network)

BOOST_AUTO_TEST_CASE(parse_urls) {
  auto u = parse_url("wss://api.example.com/v1/listen?model=nova&x=1");
  BOOST_TEST(u.scheme == "wss");
  BOOST_TEST(u.host == "api.example.com");
  BOOST_TEST(u.port == "443");
  BOOST_TEST(u.target == "/v1/listen?model=nova&x=1");
  auto l = parse_url("http://localhost:7860");
  BOOST_TEST(l.port == "7860");
  BOOST_TEST(l.target == "/");
  BOOST_CHECK_THROW(parse_url("nonsense"), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(sse_events_split_across_chunks) {
  SSEParser p;
  auto e1 = p.feed("data: {\"a\":");
  BOOST_TEST(e1.empty());
  auto e2 = p.feed("1}\n\ndata: [DONE]\n\n: comment\n");
  BOOST_REQUIRE_EQUAL(e2.size(), 2u);
  BOOST_TEST(e2[0].data == "{\"a\":1}");
  BOOST_TEST(e2[1].data == "[DONE]");
}

BOOST_AUTO_TEST_CASE(url_encoding) { BOOST_TEST(url_encode("a b&c") == "a%20b%26c"); }

BOOST_AUTO_TEST_CASE(stalled_server_times_out) {
  run_sync([]() -> Awaitable<void> {
    MockHttpServer server(co_await boost::asio::this_coro::executor, MockHttpResponse{.delay_secs = 1.0});
    int timed_out = 0;
    try {
      co_await HttpClient::request("POST", server.url(), {}, "x", Seconds(0.2));
    } catch (const boost::system::system_error&) {
      ++timed_out;
    }
    try {
      co_await HttpClient::stream("POST", server.url(), {}, "x", [](std::string_view) -> Awaitable<void> { co_return; },
                                  Seconds(5), Seconds(0.2));
    } catch (const boost::system::system_error&) {
      ++timed_out;
    }
    BOOST_TEST(timed_out == 2);
  }());
}

BOOST_AUTO_TEST_CASE(a_busy_server_is_retried_but_a_bad_request_is_not) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await boost::asio::this_coro::executor;
    int calls = 0;
    MockHttpServer flaky(ex, [&](const MockHttpRequest&) {
      MockHttpResponse r;
      r.status = ++calls < 3 ? 503 : 200;
      r.body = "{}";
      return r;
    });
    auto ok = co_await HttpClient::request("POST", flaky.url(), {}, "x");
    BOOST_TEST(ok.status == 200);
    BOOST_TEST(calls == 3);

    int bad_calls = 0;
    MockHttpServer bad(ex, [&](const MockHttpRequest&) {
      ++bad_calls;
      return MockHttpResponse{.status = 400};
    });
    int status = 0;
    try {
      co_await HttpClient::request("POST", bad.url(), {}, "x");
    } catch (const HttpError& e) {
      status = e.status();
    }
    BOOST_TEST(status == 400);
    BOOST_TEST(bad_calls == 1);

    int down_calls = 0;
    MockHttpServer down(ex, [&](const MockHttpRequest&) {
      ++down_calls;
      return MockHttpResponse{.status = 429};
    });
    status = 0;
    try {
      co_await HttpClient::stream("POST", down.url(), {}, "x", [](std::string_view) -> Awaitable<void> { co_return; });
    } catch (const HttpError& e) {
      status = e.status();
    }
    BOOST_TEST(status == 429);
    BOOST_TEST(down_calls == 3);  // the first try and two retries
  }());
}

BOOST_AUTO_TEST_CASE(retry_after_sets_the_wait_and_a_long_one_gives_up) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await boost::asio::this_coro::executor;
    int calls = 0;
    MockHttpServer limited(ex, [&](const MockHttpRequest&) {
      MockHttpResponse r;
      r.status = ++calls < 2 ? 429 : 200;
      r.headers.emplace_back("Retry-After", "1");
      return r;
    });
    auto start = std::chrono::steady_clock::now();
    co_await HttpClient::request("POST", limited.url(), {}, "x");
    BOOST_TEST((std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(950)));

    int long_calls = 0;
    MockHttpServer slow(ex, [&](const MockHttpRequest&) {
      ++long_calls;
      MockHttpResponse r;
      r.status = 429;
      r.headers.emplace_back("Retry-After", "60");
      return r;
    });
    std::optional<double> asked;
    try {
      co_await HttpClient::request("POST", slow.url(), {}, "x");
    } catch (const HttpError& e) {
      asked = e.retry_after_secs();
    }
    BOOST_TEST(long_calls == 1);
    BOOST_REQUIRE(asked);
    BOOST_TEST(*asked == 60.0);
  }());
}

BOOST_AUTO_TEST_CASE(the_retry_warning_masks_a_key_in_the_error_body) {
  std::string logged;
  logger::set_sink([&](logger::Level, std::string_view message) { logged += message; });
  run_sync([]() -> Awaitable<void> {
    int calls = 0;
    MockHttpServer server(co_await boost::asio::this_coro::executor, [&](const MockHttpRequest&) {
      MockHttpResponse r;
      r.status = ++calls < 2 ? 503 : 200;
      r.body = R"({"api_key": "hunter2secret"})";
      return r;
    });
    co_await HttpClient::request("POST", server.url(), {}, "x");
  }());
  logger::set_sink({});
  BOOST_TEST(logged.find("retrying") != std::string::npos);
  BOOST_TEST(logged.find("hunter2secret") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(credentials_need_tls_off_the_local_network) {
  auto sends = [](const std::string& url) {
    try {
      run_sync(HttpClient::request("GET", url, {{"Authorization", "Bearer k"}}, {}, Seconds(0.2)));
    } catch (const InsecureUrlError&) {
      return false;
    } catch (...) {
    }
    return true;  // got past the guard (then failed to connect, which is fine here)
  };
  BOOST_TEST(!sends("http://api.example.com/v1"));
  BOOST_TEST(!sends("http://8.8.8.8/v1"));
  BOOST_TEST(!sends("http://172.32.0.1/v1"));
  BOOST_TEST(sends("http://localhost:1/v1"));
  BOOST_TEST(sends("http://127.0.0.1:1/v1"));
  BOOST_TEST(sends("http://ovms:1/v1"));
  BOOST_TEST(sends("http://172.20.0.2:1/v1"));
  BOOST_CHECK_THROW(run_sync(WebsocketClient::connect("ws://api.example.com/x", {{"xi-api-key", "k"}})), InsecureUrlError);
  // No credential, no guard.
  bool refused = false;
  try {
    run_sync(HttpClient::request("GET", "http://203.0.113.1/", {}, {}, Seconds(0.2)));
  } catch (const InsecureUrlError&) {
    refused = true;
  } catch (...) {
  }
  BOOST_TEST(!refused);
}

// Needs internet access: run with --run_test=network/live_https_request
BOOST_AUTO_TEST_CASE(live_https_request, *boost::unit_test::disabled()) {
  auto res = run_sync(HttpClient::request("GET", "https://www.google.com/"));
  BOOST_TEST(res.status == 200);
}

BOOST_AUTO_TEST_SUITE_END()
