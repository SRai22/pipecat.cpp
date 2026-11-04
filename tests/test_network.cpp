#include <boost/test/unit_test.hpp>

#include "pipecat/testing/utils.hpp"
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

// Needs internet access: run with --run_test=network/live_https_request
BOOST_AUTO_TEST_CASE(live_https_request, *boost::unit_test::disabled()) {
  auto res = run_sync(HttpClient::request("GET", "https://www.google.com/"));
  BOOST_TEST(res.status == 200);
}

BOOST_AUTO_TEST_SUITE_END()
