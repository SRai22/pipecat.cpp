#include <boost/test/unit_test.hpp>

#include <map>
#include <string>
#include <vector>

#include "multipart_parse.hpp"
#include "pipecat/services/openai/stt.hpp"
#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
using namespace pipecat_test;

namespace {

struct Run {
  std::vector<MockHttpRequest> requests;
  std::vector<std::string> texts;
  size_t errors = 0;
};

Awaitable<Run> run_utterance(std::string body, OpenAISTTOptions options = {}) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpResponse response;
  response.body = std::move(body);
  MockHttpServer server(ex, std::move(response));
  options.base_url = "http://127.0.0.1:" + std::to_string(server.port()) + "/v3";
  RunTestOptions run_options;
  run_options.frames_to_send = {std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                                std::make_shared<InputAudioRawFrame>(std::string(3200, 1), 16000, 1),
                                std::make_shared<VADUserStoppedSpeakingFrame>(0.2)};
  auto result = co_await run_test(std::make_shared<OpenAISTTService>(std::move(options)), std::move(run_options));
  Run out;
  out.requests = server.requests();
  for (auto& f : result.down)
    if (auto* t = frame_cast<TranscriptionFrame>(f)) out.texts.push_back(t->text);
  for (auto& f : result.up)
    if (frame_cast<ErrorFrame>(f)) ++out.errors;
  co_return out;
}

std::map<std::string, std::string> fields_of(const MockHttpRequest& req) {
  std::map<std::string, std::string> out;
  for (auto& p : parse_multipart(req.header("content-type"), req.body)) out[p.name] = p.data;
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(openai_stt)

BOOST_AUTO_TEST_CASE(uploads_a_wav_and_pushes_the_trimmed_text) {
  OpenAISTTOptions options;
  options.model = "whisper";
  options.language = "en";
  auto run = run_sync(run_utterance(R"({"text":" hello there "})", options));

  BOOST_REQUIRE_EQUAL(run.requests.size(), 1u);
  auto& req = run.requests[0];
  BOOST_TEST(req.method == "POST");
  BOOST_TEST(req.target == "/v3/audio/transcriptions");
  BOOST_TEST(req.header("authorization").empty());  // no key, no header
  auto fields = fields_of(req);
  BOOST_TEST(fields["file"].substr(0, 4) == "RIFF");
  BOOST_TEST(fields["model"] == "whisper");
  BOOST_TEST(fields["language"] == "en");
  BOOST_TEST(fields["response_format"] == "json");
  BOOST_TEST(fields.count("prompt") == 0u);
  BOOST_TEST(run.texts == std::vector<std::string>{"hello there"});
  BOOST_TEST(run.errors == 0u);
}

BOOST_AUTO_TEST_CASE(blank_text_pushes_nothing) {
  auto run = run_sync(run_utterance(R"({"text":"  "})"));
  BOOST_TEST(run.texts.empty());
  BOOST_TEST(run.errors == 0u);
}

BOOST_AUTO_TEST_CASE(a_response_without_text_is_an_error) {
  auto run = run_sync(run_utterance(R"({"error":"no such model"})"));
  BOOST_TEST(run.texts.empty());
  BOOST_TEST(run.errors == 1u);
}

BOOST_AUTO_TEST_SUITE_END()
