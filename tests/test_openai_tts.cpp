#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "pipecat/services/openai/tts.hpp"
#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/transports/websocket/connection.hpp"  // wav_header()

using namespace pipecat;

namespace {

struct Run {
  std::vector<MockHttpRequest> requests;
  std::string audio;
  int rate = 0;
  size_t errors = 0;
};

Awaitable<Run> speak(std::string body, double delay_secs = 0, double idle_timeout_secs = 120) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpResponse response;
  response.body = std::move(body);
  response.delay_secs = delay_secs;
  MockHttpServer server(ex, std::move(response));
  OpenAITTSOptions options;
  options.base_url = "http://127.0.0.1:" + std::to_string(server.port()) + "/v3";
  options.tts.sample_rate = 24000;
  options.stream_idle_timeout_secs = idle_timeout_secs;
  RunTestOptions run_options;
  run_options.frames_to_send = {std::make_shared<TTSSpeakFrame>("Hello there.")};
  auto result = co_await run_test(std::make_shared<OpenAITTSService>(std::move(options)), std::move(run_options));
  Run out;
  out.requests = server.requests();
  for (auto& f : result.down)
    if (auto* a = frame_cast<TTSAudioRawFrame>(f)) {
      out.audio += a->audio;
      out.rate = a->sample_rate;
    }
  for (auto& f : result.up)
    if (frame_cast<ErrorFrame>(f)) ++out.errors;
  co_return out;
}

std::string samples(std::vector<int16_t> v) { return std::string(reinterpret_cast<const char*>(v.data()), v.size() * 2); }

/// A mono WAV of 32-bit floats, as OpenVINO Model Server sends.
std::string float_wav(std::vector<float> v) {
  std::string data(reinterpret_cast<const char*>(v.data()), v.size() * 4);
  std::string wav = wav_header(data.size(), 24000, 1);
  uint16_t format = 3, align = 4, bits = 32;
  uint32_t bytes_per_second = 24000 * 4;
  std::memcpy(wav.data() + 20, &format, 2);
  std::memcpy(wav.data() + 28, &bytes_per_second, 4);
  std::memcpy(wav.data() + 32, &align, 2);
  std::memcpy(wav.data() + 34, &bits, 2);
  return wav + data;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(openai_tts)

BOOST_AUTO_TEST_CASE(a_silent_server_fails_after_the_idle_timeout) {
  auto run = run_sync(speak("ignored", 1.0, 0.2));
  BOOST_TEST(run.errors >= 1u);  // the timeout, then the empty context
  BOOST_TEST(run.requests.size() == 1u);  // a timeout is not retried
  BOOST_TEST(run.audio.empty());
}

BOOST_AUTO_TEST_CASE(raw_pcm_passes_through_and_no_key_sends_no_header) {
  auto pcm = samples({1, -2, 3, -4});
  auto run = run_sync(speak(pcm));
  BOOST_REQUIRE_EQUAL(run.requests.size(), 1u);
  BOOST_TEST(run.requests[0].target == "/v3/audio/speech");
  BOOST_TEST(run.requests[0].header("authorization").empty());
  BOOST_TEST(run.audio == pcm);
  BOOST_TEST(run.errors == 0u);
}

BOOST_AUTO_TEST_CASE(a_float_wav_becomes_16_bit_pcm) {
  auto run = run_sync(speak(float_wav({0.0f, 1.0f, -1.0f, 2.0f, 0.5f})));
  BOOST_TEST(run.audio == samples({0, 32767, -32767, 32767, 16383}));
  BOOST_TEST(run.rate == 24000);
  BOOST_TEST(run.errors == 0u);
}

BOOST_AUTO_TEST_CASE(a_16_bit_wav_loses_its_header) {
  auto pcm = samples({7, 8, 9});
  auto run = run_sync(speak(wav_header(pcm.size(), 24000, 1) + pcm));
  BOOST_TEST(run.audio == pcm);
}

BOOST_AUTO_TEST_CASE(a_broken_wav_is_an_error_not_noise) {
  auto run = run_sync(speak("RIFF\x10"));
  BOOST_TEST(run.audio.empty());
  BOOST_TEST(run.errors >= 1u);
}

BOOST_AUTO_TEST_SUITE_END()
