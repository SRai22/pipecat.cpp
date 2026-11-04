#include <boost/test/unit_test.hpp>

#include "pipecat/tests/mock_http_server.hpp"
#include "pipecat/tests/utils.hpp"
#include "pipecat/utils/errors.hpp"
#include "pipecat/utils/network.hpp"

using namespace pipecat;

namespace {

struct Part {
  std::string name;
  std::string filename;
  std::string content_type;
  std::string data;
};

std::string param(const std::string& header, const std::string& key) {
  auto at = header.find(key + "=\"");
  if (at == std::string::npos) return {};
  at += key.size() + 2;
  return header.substr(at, header.find('"', at) - at);
}

/// Splits a multipart body on its boundary. Throws if the framing is wrong.
std::vector<Part> parse_multipart(const std::string& content_type, const std::string& body) {
  auto b = content_type.find("boundary=");
  if (b == std::string::npos) throw std::runtime_error("no boundary in: " + content_type);
  std::string delimiter = "--" + content_type.substr(b + 9);
  std::vector<Part> parts;
  size_t pos = body.find(delimiter);
  if (pos != 0) throw std::runtime_error("body does not start with the boundary");
  while (true) {
    pos += delimiter.size();
    if (body.compare(pos, 2, "--") == 0) {
      if (body.compare(pos + 2, 2, "\r\n") != 0) throw std::runtime_error("missing final CRLF");
      break;
    }
    if (body.compare(pos, 2, "\r\n") != 0) throw std::runtime_error("missing CRLF after boundary");
    pos += 2;
    auto headers_end = body.find("\r\n\r\n", pos);
    if (headers_end == std::string::npos) throw std::runtime_error("unterminated part headers");
    Part part;
    std::string headers = body.substr(pos, headers_end - pos);
    part.name = param(headers, "name");
    part.filename = param(headers, "filename");
    if (auto ct = headers.find("Content-Type: "); ct != std::string::npos) {
      auto end = headers.find("\r\n", ct);
      part.content_type = headers.substr(ct + 14, end == std::string::npos ? end : end - ct - 14);
    }
    size_t data_start = headers_end + 4;
    size_t next = body.find("\r\n" + delimiter, data_start);
    if (next == std::string::npos) throw std::runtime_error("unterminated part");
    part.data = body.substr(data_start, next - data_start);
    parts.push_back(std::move(part));
    pos = next + 2;
  }
  return parts;
}

struct PostResult {
  HttpResponse response;
  MockHttpRequest request;
};

/// Posts `form` with an api-key header to a local server answering 200 with a JSON body.
/// (GCC 13 crashes on braced lists passed to coroutines, so the arguments are built first.)
Awaitable<PostResult> post_form(const MultipartForm& form, bool caller_content_type = false) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpResponse canned;
  canned.body = R"({"text":"hi"})";
  MockHttpServer server(ex, canned);
  Headers headers;
  headers.emplace_back("xi-api-key", "secret");
  if (caller_content_type) headers.emplace_back("Content-Type", "text/plain");
  PostResult out;
  out.response = co_await HttpClient::post_multipart(server.url("/v1/speech-to-text?enable_logging=true"),
                                                     headers, form);
  out.request = server.requests().at(0);
  co_return out;
}

/// Posts to a server that answers 422 and returns the HttpError's status and message.
Awaitable<std::pair<int, std::string>> post_expecting_error() {
  auto ex = co_await asio::this_coro::executor;
  MockHttpResponse canned;
  canned.status = 422;
  canned.body = "bad model";
  MockHttpServer server(ex, canned);
  MultipartForm form;
  form.add_field("model_id", "nope");
  Headers none;
  std::exception_ptr error;
  try {
    co_await HttpClient::post_multipart(server.url("/v1/speech-to-text"), none, form);
  } catch (...) {
    error = std::current_exception();
  }
  std::pair<int, std::string> out{0, "no error"};
  if (error) {
    try {
      std::rethrow_exception(error);
    } catch (const HttpError& e) {
      out = {e.status(), e.what()};
    } catch (const std::exception& e) {
      out = {-1, e.what()};
    }
  }
  co_return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(multipart)

BOOST_AUTO_TEST_CASE(builds_fields_repeated_fields_and_a_file_in_order) {
  // Binary bytes and boundary-like text must survive: RIFF, NUL, CRLF, "--x", CRLF, NUL, 0xFF.
  std::string wav("RIFF\0\r\n--x\r\n\0\xff", 14);
  MultipartForm form("BOUNDARY");
  form.add_field("model_id", "scribe_v2").add_field("keyterms", "one").add_field("keyterms", "two");
  form.add_file("file", "audio.wav", "audio/x-wav", wav);
  BOOST_TEST(form.content_type() == "multipart/form-data; boundary=BOUNDARY");

  auto parts = parse_multipart(form.content_type(), form.body());
  BOOST_REQUIRE_EQUAL(parts.size(), 4u);
  BOOST_TEST(parts[0].name == "model_id");
  BOOST_TEST(parts[0].data == "scribe_v2");
  BOOST_TEST(parts[1].name == "keyterms");
  BOOST_TEST(parts[1].data == "one");
  BOOST_TEST(parts[2].name == "keyterms");
  BOOST_TEST(parts[2].data == "two");
  BOOST_TEST(parts[3].name == "file");
  BOOST_TEST(parts[3].filename == "audio.wav");
  BOOST_TEST(parts[3].content_type == "audio/x-wav");
  BOOST_TEST((parts[3].data == wav));
}

BOOST_AUTO_TEST_CASE(encodes_exact_bytes) {
  MultipartForm form("B");
  form.add_field("a", "1").add_file("f", "x.bin", "application/octet-stream", "Z");
  BOOST_TEST(form.body() ==
             "--B\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n"
             "--B\r\nContent-Disposition: form-data; name=\"f\"; filename=\"x.bin\"\r\n"
             "Content-Type: application/octet-stream\r\n\r\nZ\r\n"
             "--B--\r\n");
}

BOOST_AUTO_TEST_CASE(quotes_in_filenames_and_line_breaks_in_content_types_cannot_inject) {
  MultipartForm form("B");
  form.add_file("f", "a\"b.wav", "audio/x-wav\r\nX: y", "d");
  auto body = form.body();
  BOOST_TEST(body.find("filename=\"a%22b.wav\"") != std::string::npos);
  BOOST_TEST(body.find("\r\nX: y") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(random_boundaries_differ_and_names_cannot_break_the_header) {
  MultipartForm a, b;
  BOOST_TEST(a.boundary() != b.boundary());
  MultipartForm form("B");
  form.add_field("na\"me\r\nX: y", "v");
  auto parts = parse_multipart(form.content_type(), form.body());
  BOOST_REQUIRE_EQUAL(parts.size(), 1u);
  BOOST_TEST(parts[0].data == "v");
  BOOST_TEST(form.body().find("\r\nX: y") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(posts_to_a_server_and_it_receives_every_part_unchanged) {
  std::string audio(3000, 'a');
  for (size_t i = 0; i < audio.size(); ++i) audio[i] = static_cast<char>(i * 7);
  MultipartForm form;
  form.add_field("model_id", "scribe_v2").add_field("keyterms", "a").add_field("keyterms", "b");
  form.add_file("file", "audio.wav", "audio/x-wav", audio);

  auto result = run_sync(post_form(form));
  BOOST_TEST(result.response.status == 200);
  BOOST_TEST(result.response.body == R"({"text":"hi"})");
  auto& req = result.request;
  BOOST_TEST(req.method == "POST");
  BOOST_TEST(req.target == "/v1/speech-to-text?enable_logging=true");
  BOOST_TEST(req.header("xi-api-key") == "secret");
  BOOST_TEST(req.header("content-type") == form.content_type());
  auto parts = parse_multipart(req.header("content-type"), req.body);
  BOOST_REQUIRE_EQUAL(parts.size(), 4u);
  BOOST_TEST(parts[1].data == "a");
  BOOST_TEST(parts[2].data == "b");
  BOOST_TEST((parts[3].data == audio));
}

BOOST_AUTO_TEST_CASE(the_multipart_content_type_replaces_one_the_caller_passed) {
  MultipartForm form;
  form.add_field("a", "1");
  auto result = run_sync(post_form(form, true));
  int content_types = 0;
  for (auto& [k, v] : result.request.headers)
    if (k == "Content-Type" || k == "content-type") ++content_types;
  BOOST_TEST(content_types == 1);
  BOOST_TEST(result.request.header("content-type") == form.content_type());
}

BOOST_AUTO_TEST_CASE(a_non_2xx_response_throws_http_error_with_status_and_body) {
  auto [status, message] = run_sync(post_expecting_error());
  BOOST_TEST(status == 422);
  BOOST_TEST(message.find("bad model") != std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
