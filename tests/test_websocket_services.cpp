// Smoke tests of the WebSocket services against a mock server: connect, send, receive one result,
// disconnect. They guard the shared connection code the services are built on.
#include <boost/test/unit_test.hpp>

#include <boost/json.hpp>

#include "pipecat/services/cartesia/tts.hpp"
#include "pipecat/services/deepgram/stt.hpp"
#include "pipecat/services/elevenlabs/stt.hpp"
#include "pipecat/services/haru/speech.hpp"
#include "pipecat/testing/mock_websocket_server.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

MockWebsocketServer* current_server = nullptr;

template <typename Service, typename Options>
Awaitable<std::pair<RunTestResult, std::vector<MockWebsocketConnection>>> run_with_server(
    Options options, std::vector<FramePtr> frames, MockWebsocketServer::Handler handler) {
  auto ex = co_await asio::this_coro::executor;
  MockWebsocketServer server(ex, std::move(handler));
  current_server = &server;
  options.url = server.url();
  auto service = std::make_shared<Service>(std::move(options));
  RunTestOptions run_options;
  run_options.frames_to_send = std::move(frames);
  auto result = co_await run_test(service, std::move(run_options));
  current_server = nullptr;
  co_return std::make_pair(std::move(result), server.connections());
}

FramePtr wait_messages(size_t n) {
  return wait_until_frame([n] {
    size_t found = 0;
    for (auto& c : current_server->connections()) found += c.messages.size();
    return found >= n;
  });
}

FramePtr audio(size_t bytes = 3200) { return std::make_shared<InputAudioRawFrame>(std::string(bytes, '\0'), 16000, 1); }

template <typename T>
size_t count_of(const std::vector<FramePtr>& frames) {
  size_t n = 0;
  for (auto& f : frames)
    if (is<T>(f)) ++n;
  return n;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(websocket_services)

BOOST_AUTO_TEST_CASE(cartesia_tts_streams_audio_for_a_sentence) {
  auto handler = [](const std::string& message) -> std::vector<std::string> {
    auto msg = json::parse(message).as_object();
    std::string context_id(msg.at("context_id").as_string());
    if (msg.contains("cancel")) return {};
    if (msg.at("continue").as_bool())
      return {json::serialize(json::object{{"type", "chunk"}, {"context_id", context_id}, {"data", std::string(440, 'A')}})};
    return {json::serialize(json::object{{"type", "done"}, {"context_id", context_id}})};
  };
  CartesiaTTSOptions options;
  options.api_key = "key";
  options.voice_id = "voice";
  auto [result, connections] = run_sync(run_with_server<CartesiaTTSService>(
      options, {std::make_shared<TTSSpeakFrame>("Hello there."), wait_until_frame([] { return false; }, 0.8)}, handler));
  BOOST_REQUIRE_EQUAL(connections.size(), 1u);
  BOOST_TEST(connections[0].header("X-API-Key") == "key");
  BOOST_TEST(connections[0].closed);
  BOOST_TEST(count_of<TTSAudioRawFrame>(result.down) >= 1u);
  BOOST_TEST(count_of<TTSStoppedFrame>(result.down) == 1u);
}

BOOST_AUTO_TEST_CASE(deepgram_stt_sends_audio_and_returns_a_transcription) {
  auto handler = [](const std::string& message) -> std::vector<std::string> {
    if (message.find("CloseStream") != std::string::npos) return {};
    return {R"({"type":"Results","is_final":true,"channel":{"alternatives":[{"transcript":"hello world"}]}})"};
  };
  DeepgramSTTOptions options;
  options.api_key = "key";
  auto [result, connections] = run_sync(run_with_server<DeepgramSTTService>(
      options, {audio(), wait_until_frame([](const RunTestResult& r) { return count_of<TranscriptionFrame>(r.down) >= 1; })},
      handler));
  BOOST_REQUIRE_EQUAL(connections.size(), 1u);
  BOOST_TEST(connections[0].header("Authorization") == "Token key");
  BOOST_TEST(connections[0].closed);
  BOOST_REQUIRE_EQUAL(count_of<TranscriptionFrame>(result.down), 1u);
  for (auto& f : result.down)
    if (auto* t = frame_cast<TranscriptionFrame>(f)) BOOST_TEST(t->text == "hello world");
}

BOOST_AUTO_TEST_CASE(elevenlabs_realtime_stt_sends_audio_and_returns_a_transcription) {
  auto handler = [](const std::string& message) -> std::vector<std::string> {
    auto msg = json::parse(message).as_object();
    if (msg.at("message_type").as_string() != "input_audio_chunk") return {};
    return {R"({"message_type":"committed_transcript","text":"hello there"})"};
  };
  ElevenLabsRealtimeSTTOptions options;
  options.api_key = "key";
  auto run = [&]() -> Awaitable<std::pair<RunTestResult, std::vector<MockWebsocketConnection>>> {
    auto ex = co_await asio::this_coro::executor;
    MockWebsocketServer server(ex, handler);
    current_server = &server;
    options.base_url = server.url();
    auto service = std::make_shared<ElevenLabsRealtimeSTTService>(options);
    RunTestOptions run_options;
    run_options.frames_to_send = {audio(),
                                  wait_until_frame([](const RunTestResult& r) { return count_of<TranscriptionFrame>(r.down) >= 1; })};
    auto result = co_await run_test(service, std::move(run_options));
    current_server = nullptr;
    co_return std::make_pair(std::move(result), server.connections());
  };
  auto [result, connections] = run_sync(run());
  BOOST_REQUIRE_EQUAL(connections.size(), 1u);
  BOOST_TEST(connections[0].header("xi-api-key") == "key");
  BOOST_TEST(connections[0].closed);
  BOOST_TEST(count_of<TranscriptionFrame>(result.down) == 1u);
}

BOOST_AUTO_TEST_CASE(deepgram_stt_reconnects_on_demand_when_audio_arrives_after_a_server_close) {
  auto handler = [](const std::string&) -> std::vector<std::string> { return {}; };
  auto closed = std::make_shared<bool>(false);
  auto close_once = wait_until_frame([closed] {
    if (!*closed) {
      *closed = true;
      current_server->close_connection(0, /*abrupt=*/false);
    }
    return current_server->connections().size() >= 1 && current_server->connections()[0].closed;
  });
  DeepgramSTTOptions options;
  options.api_key = "key";
  // The first audio after the close starts the connect and is dropped; the next one is sent.
  auto reconnected = wait_until_frame([] { return current_server->connections().size() >= 2; });
  auto [result, connections] = run_sync(run_with_server<DeepgramSTTService>(
      options,
      {close_once, audio(), reconnected, audio(),
       wait_until_frame([] {
         return current_server->connections().size() >= 2 && !current_server->connections()[1].messages.empty();
       })},
      handler));
  BOOST_REQUIRE_EQUAL(connections.size(), 2u);
  BOOST_TEST(connections[1].messages.size() >= 1u);
}

BOOST_AUTO_TEST_CASE(haru_speech_sends_its_settings_and_turns_the_transcript_into_frames) {
  auto handler = [](const std::string& message) -> std::vector<std::string> {
    auto msg = json::parse(message).as_object();
    if (!msg.contains("speak_first")) return {};
    return {R"({"type":"ready"})", R"({"type":"text","text":" Hello"})", R"({"type":"text","text":""})",
            R"({"type":"text","text":" there."})"};
  };
  HaruSpeechOptions options;
  options.session["speak_first"] = true;
  options.session["preset"] = "Language practice partner";
  auto [result, connections] = run_sync(run_with_server<HaruSpeechService>(
      options, {audio(), wait_until_frame([](const RunTestResult& r) { return count_of<TTSTextFrame>(r.down) >= 1; })},
      handler));
  BOOST_REQUIRE_EQUAL(connections.size(), 1u);
  BOOST_REQUIRE_GE(connections[0].messages.size(), 1u);
  auto settings = json::parse(connections[0].messages[0]).as_object();
  BOOST_TEST(settings.at("speak_first").as_bool());
  BOOST_TEST(settings.at("preset").as_string() == "Language practice partner");
  BOOST_TEST(connections[0].closed);
  BOOST_REQUIRE_EQUAL(count_of<TTSTextFrame>(result.down), 1u);  // the pieces make one frame
  for (auto& f : result.down)
    if (auto* t = frame_cast<TTSTextFrame>(f)) {
      BOOST_TEST(t->text == "Hello there.");  // the pieces make one sentence
      BOOST_TEST(t->text_type == TextType::SENTENCE);
    }
  BOOST_TEST(count_of<InputAudioRawFrame>(result.down) == 0u);  // the user's audio ends at the service
}

BOOST_AUTO_TEST_SUITE_END()
