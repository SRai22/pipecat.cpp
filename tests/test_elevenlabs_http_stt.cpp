#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "multipart_parse.hpp"
#include "pipecat/services/elevenlabs/stt.hpp"
#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
using namespace pipecat_test;
namespace json = boost::json;

namespace {

constexpr int RATE = 16000;

FramePtr audio(int value) {
  return std::make_shared<InputAudioRawFrame>(std::string(3200, static_cast<char>(value)), RATE, 1);
}
FramePtr started() { return std::make_shared<VADUserStartedSpeakingFrame>(0.2); }
FramePtr stopped() { return std::make_shared<VADUserStoppedSpeakingFrame>(0.2); }

std::vector<FramePtr> one_utterance() { return {started(), audio(1), audio(2), stopped()}; }

std::vector<TranscriptionFrame*> transcripts(const std::vector<FramePtr>& frames) {
  std::vector<TranscriptionFrame*> out;
  for (auto& f : frames)
    if (auto* t = frame_cast<TranscriptionFrame>(f)) out.push_back(t);
  return out;
}

size_t error_count(const std::vector<FramePtr>& frames) {
  size_t n = 0;
  for (auto& f : frames)
    if (auto* e = frame_cast<ErrorFrame>(f)) {
      ++n;
      BOOST_TEST(!e->fatal);
    }
  return n;
}

std::map<std::string, std::vector<std::string>> fields_of(const MockHttpRequest& req) {
  std::map<std::string, std::vector<std::string>> out;
  for (auto& p : parse_multipart(req.header("content-type"), req.body)) out[p.name].push_back(p.data);
  return out;
}

/// An STT pointed at `server`, with the options a test wants on top of the defaults.
std::shared_ptr<ElevenLabsSTTService> make_stt(const MockHttpServer& server, ElevenLabsSTTOptions options = {}) {
  options.api_key = "secret";
  options.base_url = "http://127.0.0.1:" + std::to_string(server.port());
  return std::make_shared<ElevenLabsSTTService>(std::move(options));
}

MockHttpResponse text_response(const std::string& body) {
  MockHttpResponse r;
  r.body = body;
  return r;
}

/// Runs one utterance through an STT backed by a server answering `response`.
struct Run {
  std::vector<MockHttpRequest> requests;
  RunTestResult result;
};

Awaitable<Run> run_utterance(MockHttpResponse response, ElevenLabsSTTOptions options = {},
                             std::vector<FramePtr> frames = one_utterance()) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpServer server(ex, std::move(response));
  auto stt = make_stt(server, std::move(options));
  RunTestOptions run_options;
  run_options.frames_to_send = std::move(frames);
  Run out;
  out.result = co_await run_test(stt, std::move(run_options));
  out.requests = server.requests();
  co_return out;
}

/// Wraps `transcribe()` as a caller might: tags the response with extra data.
class TaggingSTT : public ElevenLabsSTTService {
 public:
  using ElevenLabsSTTService::ElevenLabsSTTService;
  std::vector<size_t> wav_sizes;

 protected:
  Awaitable<json::object> transcribe(std::string wav) override {
    wav_sizes.push_back(wav.size());
    json::object canned{{"text", "tagged"}, {"language_code", "fra"}};
    canned["_ticket"] = 7;
    co_return canned;
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(elevenlabs_http_stt)

BOOST_AUTO_TEST_CASE(request_has_the_expected_url_headers_and_form) {
  ElevenLabsSTTOptions options;
  options.keyterms = {"alpha", "beta"};
  options.extra_query_params = {{"enable_logging", "true"}};
  options.extra_form_fields = {{"timestamps_granularity", "none"}, {"diarize", "false"}, {"temperature", "0"}};
  auto run = run_sync(run_utterance(text_response(R"({"text":"hello","language_code":"eng"})"), options));

  BOOST_REQUIRE_EQUAL(run.requests.size(), 1u);
  auto& req = run.requests[0];
  BOOST_TEST(req.method == "POST");
  BOOST_TEST(req.target == "/v1/speech-to-text?enable_logging=true");
  BOOST_TEST(req.header("xi-api-key") == "secret");
  auto parts = parse_multipart(req.header("content-type"), req.body);
  BOOST_REQUIRE_GE(parts.size(), 1u);
  BOOST_TEST(parts[0].name == "file");
  BOOST_TEST(parts[0].filename == "audio.wav");
  BOOST_TEST(parts[0].content_type == "audio/x-wav");
  BOOST_TEST(parts[0].data.substr(0, 4) == "RIFF");
  BOOST_TEST(parts[0].data.size() == 44u + 2 * 3200u + 16000u);

  auto fields = fields_of(req);
  BOOST_TEST(fields["model_id"] == std::vector<std::string>{"scribe_v2"});
  BOOST_TEST(fields["keyterms"] == (std::vector<std::string>{"alpha", "beta"}));
  BOOST_TEST(fields["timestamps_granularity"] == std::vector<std::string>{"none"});
  BOOST_TEST(fields["diarize"] == std::vector<std::string>{"false"});
  BOOST_TEST(fields["temperature"] == std::vector<std::string>{"0"});
  // Unset options are not sent.
  BOOST_TEST(!fields.contains("language_code"));
  BOOST_TEST(!fields.contains("tag_audio_events"));
}

BOOST_AUTO_TEST_CASE(language_and_audio_event_tagging_are_sent_when_set) {
  ElevenLabsSTTOptions options;
  options.language = "en";
  options.tag_audio_events = false;
  auto run = run_sync(run_utterance(text_response(R"({"text":"hi"})"), options));
  BOOST_REQUIRE_EQUAL(run.requests.size(), 1u);
  auto fields = fields_of(run.requests[0]);
  BOOST_TEST(fields["language_code"] == std::vector<std::string>{"en"});
  BOOST_TEST(fields["tag_audio_events"] == std::vector<std::string>{"false"});
  BOOST_TEST(run.requests[0].target == "/v1/speech-to-text");
}

BOOST_AUTO_TEST_CASE(form_fields_are_sent_in_a_fixed_order_and_query_values_are_url_encoded) {
  ElevenLabsSTTOptions options;
  options.language = "en";
  options.tag_audio_events = true;
  options.keyterms = {"alpha", "beta"};
  options.extra_form_fields = {{"timestamps_granularity", "none"}, {"diarize", "false"}};
  options.extra_query_params = {{"a b", "c&d"}, {"enable_logging", "true"}};
  auto run = run_sync(run_utterance(text_response(R"({"text":"hi"})"), options));
  BOOST_REQUIRE_EQUAL(run.requests.size(), 1u);
  auto& req = run.requests[0];
  BOOST_TEST(req.target == "/v1/speech-to-text?a%20b=c%26d&enable_logging=true");
  std::vector<std::string> names;
  for (auto& p : parse_multipart(req.header("content-type"), req.body)) names.push_back(p.name);
  std::vector<std::string> expected{"file",   "model_id", "language_code",          "tag_audio_events",
                                    "keyterms", "keyterms", "timestamps_granularity", "diarize"};
  BOOST_TEST(names == expected, boost::test_tools::per_element());
  BOOST_TEST(fields_of(req)["tag_audio_events"] == std::vector<std::string>{"true"});
}

BOOST_AUTO_TEST_CASE(a_response_with_text_becomes_one_finalized_transcript_with_the_whole_body) {
  auto run = run_sync(run_utterance(
      text_response(R"({"text":"  hello there  ","language_code":"spa","language_probability":0.98})")));
  auto t = transcripts(run.result.down);
  BOOST_REQUIRE_EQUAL(t.size(), 1u);
  BOOST_TEST(t[0]->text == "hello there");
  BOOST_TEST(t[0]->finalized);
  BOOST_REQUIRE(t[0]->language.has_value());
  BOOST_TEST(*t[0]->language == "spa");
  BOOST_REQUIRE(t[0]->result.is_object());
  BOOST_TEST(t[0]->result.as_object().at("language_probability").as_double() == 0.98);
  BOOST_TEST(error_count(run.result.up) == 0u);
}

BOOST_AUTO_TEST_CASE(a_missing_language_code_defaults_to_eng) {
  auto run = run_sync(run_utterance(text_response(R"({"text":"hi"})")));
  auto t = transcripts(run.result.down);
  BOOST_REQUIRE_EQUAL(t.size(), 1u);
  BOOST_REQUIRE(t[0]->language.has_value());
  BOOST_TEST(*t[0]->language == "eng");
}

BOOST_AUTO_TEST_CASE(empty_text_pushes_no_transcript_and_no_error) {
  auto run = run_sync(run_utterance(text_response(R"({"text":"   ","language_code":"eng"})")));
  BOOST_TEST(run.requests.size() == 1u);
  BOOST_TEST(transcripts(run.result.down).empty());
  BOOST_TEST(error_count(run.result.up) == 0u);
}

BOOST_AUTO_TEST_CASE(a_server_error_pushes_a_non_fatal_error_and_no_transcript) {
  MockHttpResponse failing;
  failing.status = 500;
  failing.body = "upstream down";
  auto run = run_sync(run_utterance(failing));
  BOOST_TEST(transcripts(run.result.down).empty());
  BOOST_TEST(error_count(run.result.up) == 1u);
}

BOOST_AUTO_TEST_CASE(a_response_that_is_not_a_json_object_pushes_an_error) {
  auto run = run_sync(run_utterance(text_response("not json")));
  BOOST_TEST(transcripts(run.result.down).empty());
  BOOST_TEST(error_count(run.result.up) == 1u);
}

BOOST_AUTO_TEST_CASE(a_slow_response_times_out_and_pushes_an_error) {
  MockHttpResponse slow = text_response(R"({"text":"late"})");
  slow.delay_secs = 1.0;
  ElevenLabsSTTOptions options;
  options.request_timeout_secs = 0.2;
  auto run = run_sync(run_utterance(slow, options));
  BOOST_TEST(transcripts(run.result.down).empty());
  BOOST_TEST(error_count(run.result.up) == 1u);
}

BOOST_AUTO_TEST_CASE(a_subclass_can_wrap_transcribe) {
  ElevenLabsSTTOptions options;
  options.api_key = "secret";
  auto stt = std::make_shared<TaggingSTT>(options);
  auto r = run_sync(run_test(stt, {.frames_to_send = one_utterance()}));
  BOOST_REQUIRE_EQUAL(stt->wav_sizes.size(), 1u);
  BOOST_TEST(stt->wav_sizes[0] == 44u + 2 * 3200u + 16000u);
  auto t = transcripts(r.down);
  BOOST_REQUIRE_EQUAL(t.size(), 1u);
  BOOST_TEST(t[0]->text == "tagged");
  BOOST_TEST(*t[0]->language == "fra");
  BOOST_TEST(t[0]->result.as_object().at("_ticket").as_int64() == 7);
}

BOOST_AUTO_TEST_CASE(settings_are_read_for_every_request) {
  auto frames = one_utterance();
  auto count_of = [](const RunTestResult& r, auto is_type) { return std::count_if(r.down.begin(), r.down.end(), is_type); };
  frames.push_back(wait_until_frame([=](const RunTestResult& r) {
    return count_of(r, [](const FramePtr& f) { return is<TranscriptionFrame>(f); }) >= 1;
  }));
  frames.push_back(std::make_shared<STTUpdateSettingsFrame>(json::object{{"language", "fr"}, {"model", "scribe_v3"}}));
  // A data frame queued behind the update comes out only after the service has handled the update.
  frames.push_back(std::make_shared<TextFrame>("marker"));
  frames.push_back(wait_until_frame([=](const RunTestResult& r) {
    // A TranscriptionFrame is a TextFrame too, so match on the text.
    return count_of(r, [](const FramePtr& f) {
             auto* t = frame_cast<TextFrame>(f);
             return t && t->text == "marker";
           }) >= 1;
  }));
  for (auto& f : one_utterance()) frames.push_back(f);
  auto run = run_sync(run_utterance(text_response(R"({"text":"ok"})"), ElevenLabsSTTOptions{}, frames));
  BOOST_REQUIRE_EQUAL(run.requests.size(), 2u);
  auto first = fields_of(run.requests[0]);
  auto second = fields_of(run.requests[1]);
  BOOST_TEST(!first.contains("language_code"));
  BOOST_TEST(first["model_id"] == std::vector<std::string>{"scribe_v2"});
  BOOST_TEST(second["language_code"] == std::vector<std::string>{"fr"});
  BOOST_TEST(second["model_id"] == std::vector<std::string>{"scribe_v3"});
}

BOOST_AUTO_TEST_SUITE_END()
