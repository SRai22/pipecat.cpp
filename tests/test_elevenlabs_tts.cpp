#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include "pipecat/services/elevenlabs/tts.hpp"
#include "pipecat/testing/mock_websocket_server.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Answers ElevenLabs the way the real service does for a closed context: with isFinal.
std::vector<std::string> answer_like_elevenlabs(const std::string& message) {
  boost::system::error_code ec;
  auto parsed = json::parse(message, ec);
  if (ec || !parsed.is_object()) return {};
  auto& msg = parsed.as_object();
  auto* close = msg.if_contains("close_context");
  auto* id = msg.if_contains("context_id");
  if (close && close->is_bool() && close->as_bool() && id && id->is_string())
    return {json::serialize(json::object{{"contextId", id->as_string()}, {"isFinal", true}})};
  // Real text gets a chunk of audio back (330 zero bytes, base64 of zeros is all 'A').
  auto* text = msg.if_contains("text");
  if (text && text->is_string() && text->as_string() != " " && !text->as_string().empty() && id && id->is_string())
    return {json::serialize(json::object{{"contextId", id->as_string()}, {"audio", std::string(440, 'A')}})};
  return {};
}

struct Observed {
  std::vector<MockWebsocketConnection> connections;
  RunTestResult result;
};

MockWebsocketServer* current_server = nullptr;  // the server of the run in progress

/// Wait steps for a run's frames: until the mock has seen `n` connections, or `n` messages containing `text`.
FramePtr wait_connections(size_t n) {
  return wait_until_frame([n] { return current_server->connections().size() >= n; });
}

FramePtr wait_messages(std::string text, size_t n = 1) {
  return wait_until_frame([text = std::move(text), n] {
    size_t found = 0;
    for (auto& c : current_server->connections())
      for (auto& m : c.messages)
        if (m.find(text) != std::string::npos) ++found;
    return found >= n;
  });
}

/// Runs `frames` through a TTS service pointed at a mock server.
Awaitable<Observed> run_against_mock(ElevenLabsTTSOptions options, std::vector<FramePtr> frames,
                                     int audio_out_sample_rate = 24000,
                                     MockWebsocketServer::Handler handler = answer_like_elevenlabs) {
  auto ex = co_await asio::this_coro::executor;
  MockWebsocketServer server(ex, std::move(handler));
  current_server = &server;
  options.api_key = "secret";
  options.voice_id = options.voice_id.empty() ? "voice1" : options.voice_id;
  options.url = server.url();
  auto tts = std::make_shared<ElevenLabsTTSService>(std::move(options));
  RunTestOptions run_options;
  run_options.frames_to_send = std::move(frames);
  run_options.pipeline_params.audio_out_sample_rate = audio_out_sample_rate;
  Observed out;
  out.result = co_await run_test(tts, std::move(run_options));
  out.connections = server.connections();
  current_server = nullptr;
  co_return out;
}

/// Only for checks that something does NOT happen; wait for expected events with wait_connections/wait_messages.
FramePtr quiet() { return std::make_shared<SleepFrame>(0.3); }
FramePtr speak(const std::string& text) { return std::make_shared<TTSSpeakFrame>(text); }

json::object parse_message(const std::string& text) { return json::parse(text).as_object(); }

/// The index of the first message that has `key`, or the size when none does.
size_t find_message(const MockWebsocketConnection& c, const std::string& key, size_t from = 0) {
  for (size_t i = from; i < c.messages.size(); ++i)
    if (parse_message(c.messages[i]).contains(key)) return i;
  return c.messages.size();
}

size_t error_count(const std::vector<FramePtr>& frames) {
  size_t n = 0;
  for (auto& f : frames)
    if (is<ErrorFrame>(f)) ++n;
  return n;
}

Observed observe(ElevenLabsTTSOptions options, std::vector<FramePtr> frames, int rate = 24000,
                 MockWebsocketServer::Handler handler = answer_like_elevenlabs) {
  return run_sync(run_against_mock(std::move(options), std::move(frames), rate, std::move(handler)));
}

/// Answers text with one chunk of `audio_bytes` zero bytes timed by `chars` / `starts_ms`, and a close
/// with isFinal, as ElevenLabs does.
MockWebsocketServer::Handler answer_with_alignment(size_t audio_bytes, std::vector<std::string> chars,
                                                   std::vector<int> starts_ms) {
  return [=](const std::string& message) -> std::vector<std::string> {
    auto msg = json::parse(message).as_object();
    auto* id = msg.if_contains("context_id");
    if (!id || !id->is_string()) return {};
    if (auto* close = msg.if_contains("close_context"); close && close->is_bool() && close->as_bool())
      return {json::serialize(json::object{{"contextId", id->as_string()}, {"isFinal", true}})};
    auto* text = msg.if_contains("text");
    if (!text || !text->is_string() || text->as_string() == " " || text->as_string().empty()) return {};
    json::array c, s, d;
    for (auto& ch : chars) c.emplace_back(ch);
    for (int ms : starts_ms) s.emplace_back(ms), d.emplace_back(10);
    json::object reply{{"contextId", id->as_string()},
                       {"audio", std::string(audio_bytes / 3 * 4, 'A')},  // base64 of zeros
                       {"alignment", json::object{{"chars", c}, {"charStartTimesMs", s}, {"charDurationsMs", d}}}};
    return {json::serialize(reply)};
  };
}

/// The TTS frames that went downstream, as "word" entries and audio byte counts, in order.
std::vector<std::string> spoken_sequence(const std::vector<FramePtr>& frames) {
  std::vector<std::string> out;
  for (auto& f : frames) {
    if (auto* t = frame_cast<TTSTextFrame>(f)) out.push_back("text:" + t->text);
    if (auto* a = frame_cast<TTSAudioRawFrame>(f)) out.push_back("audio:" + std::to_string(a->audio.size()));
  }
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(elevenlabs_tts)

BOOST_AUTO_TEST_CASE(output_formats_and_language_support) {
  BOOST_TEST(output_format_from_sample_rate(16000) == "pcm_16000");
  BOOST_TEST(output_format_from_sample_rate(24000) == "pcm_24000");
  BOOST_TEST(output_format_from_sample_rate(44100) == "pcm_44100");
  BOOST_CHECK_THROW(output_format_from_sample_rate(12345), std::invalid_argument);
  BOOST_TEST(elevenlabs_model_supports_language("eleven_flash_v2_5"));
  BOOST_TEST(elevenlabs_model_supports_language("eleven_turbo_v2_5"));
  BOOST_TEST(!elevenlabs_model_supports_language("eleven_multilingual_v2"));
  BOOST_TEST(!elevenlabs_model_supports_language("eleven_v3"));
}

BOOST_AUTO_TEST_CASE(connects_at_start_by_default_with_the_documented_url_and_key) {
  auto seen = observe({}, {wait_connections(1)});
  BOOST_REQUIRE_EQUAL(seen.connections.size(), 1u);
  auto& c = seen.connections[0];
  BOOST_TEST(c.target ==
             "/v1/text-to-speech/voice1/multi-stream-input?model_id=eleven_flash_v2_5&output_format=pcm_24000&auto_mode=true");
  BOOST_TEST(c.header("xi-api-key") == "secret");
}

BOOST_AUTO_TEST_CASE(a_service_that_connects_lazily_opens_nothing_until_it_has_text) {
  ElevenLabsTTSOptions lazy;
  lazy.connect_on_start = false;
  auto idle = observe(lazy, {quiet()});
  BOOST_TEST(idle.connections.empty());
  BOOST_TEST(error_count(idle.result.up) == 0u);

  auto used = observe(lazy, {speak("Hello there."), wait_messages("Hello there")});
  BOOST_REQUIRE_EQUAL(used.connections.size(), 1u);
  BOOST_TEST(find_message(used.connections[0], "text") < used.connections[0].messages.size());
}

BOOST_AUTO_TEST_CASE(language_is_sent_only_to_models_that_take_one) {
  ElevenLabsTTSOptions flash;
  flash.language = "es";
  auto with_language = observe(flash, {wait_connections(1)});
  BOOST_REQUIRE_EQUAL(with_language.connections.size(), 1u);
  BOOST_TEST(with_language.connections[0].target.find("&language_code=es") != std::string::npos);

  ElevenLabsTTSOptions multilingual;
  multilingual.model = "eleven_multilingual_v2";
  multilingual.language = "es";
  auto without = observe(multilingual, {wait_connections(1)});
  BOOST_REQUIRE_EQUAL(without.connections.size(), 1u);
  BOOST_TEST(without.connections[0].target.find("language_code") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(optional_url_parameters_are_sent_when_set) {
  ElevenLabsTTSOptions options;
  options.apply_text_normalization = "off";
  options.enable_logging = false;
  options.enable_ssml_parsing = true;
  auto seen = observe(options, {wait_connections(1)});
  BOOST_REQUIRE_EQUAL(seen.connections.size(), 1u);
  auto& target = seen.connections[0].target;
  BOOST_TEST(target.find("&apply_text_normalization=off") != std::string::npos);
  BOOST_TEST(target.find("&enable_logging=false") != std::string::npos);
  BOOST_TEST(target.find("&enable_ssml_parsing=true") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(the_output_format_follows_the_pipeline_sample_rate_and_an_unsupported_rate_fails_at_start) {
  auto cd = observe({}, {wait_connections(1)}, 44100);
  BOOST_REQUIRE_EQUAL(cd.connections.size(), 1u);
  BOOST_TEST(cd.connections[0].target.find("output_format=pcm_44100") != std::string::npos);

  auto odd = observe({}, {quiet()}, 12345);
  BOOST_TEST(odd.connections.empty());
  BOOST_TEST(error_count(odd.result.up) >= 1u);
}

BOOST_AUTO_TEST_CASE(the_first_message_of_a_context_carries_the_voice_settings) {
  ElevenLabsTTSOptions options;
  options.voice_settings = json::object{{"stability", 0.4}, {"speed", 1.1}, {"use_speaker_boost", true}};
  auto seen = observe(options, {speak("Hello there."), wait_messages("voice_settings")});
  BOOST_REQUIRE_EQUAL(seen.connections.size(), 1u);
  auto& c = seen.connections[0];
  auto init = find_message(c, "voice_settings");
  BOOST_REQUIRE_LT(init, c.messages.size());
  auto settings = parse_message(c.messages[init]).at("voice_settings").as_object();
  BOOST_TEST(settings.at("stability").as_double() == 0.4);
  BOOST_TEST(settings.at("speed").as_double() == 1.1);
  BOOST_TEST(settings.at("use_speaker_boost").as_bool());
  BOOST_TEST(!settings.contains("style"));
}

BOOST_AUTO_TEST_CASE(a_voice_setting_change_closes_the_open_context_and_reopens_it_on_the_same_connection) {
  ElevenLabsTTSOptions options;
  options.voice_settings = json::object{{"stability", 0.5}};
  std::vector<FramePtr> frames;
  frames.push_back(std::make_shared<LLMFullResponseStartFrame>());
  frames.push_back(std::make_shared<LLMTextFrame>("Hello there. Next "));
  frames.push_back(wait_messages("voice_settings"));
  frames.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"stability", 0.9}}));
  frames.push_back(wait_messages("close_context"));
  frames.push_back(std::make_shared<LLMTextFrame>("More text. "));
  frames.push_back(wait_messages("More text"));
  frames.push_back(std::make_shared<LLMFullResponseEndFrame>());
  auto seen = observe(options, frames);

  BOOST_REQUIRE_EQUAL(seen.connections.size(), 1u);  // no reconnect
  auto& c = seen.connections[0];
  auto first_init = find_message(c, "voice_settings");
  BOOST_REQUIRE_LT(first_init, c.messages.size());
  BOOST_TEST(parse_message(c.messages[first_init]).at("voice_settings").as_object().at("stability").as_double() == 0.5);

  auto closed = find_message(c, "close_context", first_init + 1);
  BOOST_REQUIRE_LT(closed, c.messages.size());
  auto second_init = find_message(c, "voice_settings", closed + 1);
  BOOST_REQUIRE_LT(second_init, c.messages.size());
  BOOST_TEST(parse_message(c.messages[second_init]).at("voice_settings").as_object().at("stability").as_double() == 0.9);
  // The same context id is reused.
  BOOST_TEST(parse_message(c.messages[second_init]).at("context_id").as_string() ==
             parse_message(c.messages[first_init]).at("context_id").as_string());
  // The second sentence follows its init.
  BOOST_TEST(find_message(c, "text", second_init + 1) < c.messages.size());
}

BOOST_AUTO_TEST_CASE(a_stale_final_does_not_end_the_context_reopened_after_a_voice_setting_change) {
  std::vector<FramePtr> frames;
  frames.push_back(std::make_shared<LLMFullResponseStartFrame>());
  frames.push_back(std::make_shared<LLMTextFrame>("Hello there. "));
  frames.push_back(wait_messages("Hello there"));
  // No wait between the update and the next text: the old context's isFinal is still on its way.
  frames.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"stability", 0.9}}));
  frames.push_back(std::make_shared<LLMTextFrame>("More text. "));
  frames.push_back(wait_messages("More text"));
  frames.push_back(std::make_shared<LLMFullResponseEndFrame>());
  auto seen = observe({}, frames);
  size_t audio = 0;
  for (auto& f : seen.result.down)
    if (is<TTSAudioRawFrame>(f)) ++audio;
  BOOST_TEST(audio >= 2u);  // the audio answering the text after the update still arrives
  BOOST_TEST(seen.connections.size() == 1u);
}

BOOST_AUTO_TEST_CASE(a_language_change_reconnects_a_connected_service_with_the_new_url) {
  ElevenLabsTTSOptions options;
  options.language = "es";
  std::vector<FramePtr> frames;
  frames.push_back(wait_connections(1));
  frames.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"language", "fr"}}));
  frames.push_back(wait_connections(2));
  auto seen = observe(options, frames);
  BOOST_REQUIRE_EQUAL(seen.connections.size(), 2u);
  BOOST_TEST(seen.connections[0].target.find("&language_code=es") != std::string::npos);
  BOOST_TEST(seen.connections[1].target.find("&language_code=fr") != std::string::npos);
  BOOST_TEST(seen.connections[1].target.find("&language_code=es") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(a_text_normalization_change_reconnects_and_a_null_over_nothing_does_not) {
  std::vector<FramePtr> frames;
  frames.push_back(wait_connections(1));
  frames.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"apply_text_normalization", "on"}}));
  frames.push_back(wait_connections(2));
  auto seen = observe({}, frames);
  BOOST_REQUIRE_EQUAL(seen.connections.size(), 2u);
  BOOST_TEST(seen.connections[0].target.find("apply_text_normalization") == std::string::npos);
  BOOST_TEST(seen.connections[1].target.find("&apply_text_normalization=on") != std::string::npos);

  std::vector<FramePtr> nulls;
  nulls.push_back(wait_connections(1));
  nulls.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"language", nullptr}}));
  nulls.push_back(quiet());
  auto unchanged = observe({}, nulls);
  BOOST_TEST(unchanged.connections.size() == 1u);
}

BOOST_AUTO_TEST_CASE(a_url_setting_change_reconnects_a_connected_service) {
  std::vector<FramePtr> frames;
  frames.push_back(wait_connections(1));
  frames.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"voice", "voice2"}}));
  frames.push_back(wait_connections(2));
  auto seen = observe({}, frames);
  BOOST_REQUIRE_EQUAL(seen.connections.size(), 2u);
  BOOST_TEST(seen.connections[0].target.find("/voice1/") != std::string::npos);
  BOOST_TEST(seen.connections[1].target.find("/voice2/") != std::string::npos);
  BOOST_TEST(seen.connections[0].closed);
}

BOOST_AUTO_TEST_CASE(a_url_setting_change_does_not_connect_a_lazy_service_but_is_used_when_it_does) {
  ElevenLabsTTSOptions lazy;
  lazy.connect_on_start = false;
  // Fresh frames for each run: a frame is not reused across pipelines.
  auto frames = [](bool with_speech) {
    std::vector<FramePtr> out;
    out.push_back(std::make_shared<TTSUpdateSettingsFrame>(json::object{{"voice", "voice2"}, {"language", "fr"}}));
    out.push_back(quiet());
    if (with_speech) {
      out.push_back(speak("Bonjour."));
      out.push_back(wait_connections(1));
    }
    return out;
  };
  auto idle = observe(lazy, frames(false));
  BOOST_TEST(idle.connections.empty());

  auto used = observe(lazy, frames(true));
  BOOST_REQUIRE_EQUAL(used.connections.size(), 1u);
  BOOST_TEST(used.connections[0].target.find("/voice2/") != std::string::npos);
  BOOST_TEST(used.connections[0].target.find("&language_code=fr") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(words_are_placed_in_the_audio_where_they_start) {
  // 16 kHz: 32 bytes per ms. 12600 bytes = 393.75 ms; "there" starts at 150 ms = byte 4800.
  auto handler = answer_with_alignment(12600, {"H", "i", " ", "t", "h", "e", "r", "e", " "},
                                       {0, 50, 100, 150, 200, 250, 300, 350, 380});
  auto seen = observe({}, {speak("Hi there"), wait_messages("Hi there"), quiet()}, 16000, handler);
  auto seq = spoken_sequence(seen.result.down);
  std::vector<std::string> expected{"text:Hi", "audio:4800", "text:there", "audio:7800"};
  BOOST_TEST(seq == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(a_word_still_open_at_the_end_of_the_context_is_pushed_on_is_final) {
  // No trailing space in the alignment: "there" only ends with the context.
  auto handler = answer_with_alignment(9600, {"H", "i", " ", "t", "h", "e", "r", "e"}, {0, 50, 100, 150, 200, 250, 300, 350});
  std::vector<FramePtr> frames{std::make_shared<LLMFullResponseStartFrame>(), std::make_shared<LLMTextFrame>("Hi there."),
                               std::make_shared<LLMFullResponseEndFrame>(), wait_messages("close_context"), quiet()};
  auto seen = observe({}, frames, 16000, handler);
  auto seq = spoken_sequence(seen.result.down);
  std::vector<std::string> expected{"text:Hi", "audio:9600", "text:there"};
  BOOST_TEST(seq == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(without_word_timestamps_the_sentence_is_one_text_frame) {
  ElevenLabsTTSOptions options;
  options.word_timestamps = false;
  auto handler = answer_with_alignment(9600, {"H", "i", " "}, {0, 50, 100});
  auto seen = observe(options, {speak("Hi there"), wait_messages("Hi there"), quiet()}, 16000, handler);
  std::vector<std::string> texts;
  for (auto& item : spoken_sequence(seen.result.down))
    if (item.starts_with("text:")) texts.push_back(item);
  std::vector<std::string> expected{"text:Hi there"};
  BOOST_TEST(texts == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(a_dropped_connection_closes_the_open_context_and_the_turn_continues_in_a_new_one) {
  auto dropped = std::make_shared<bool>(false);
  auto drop_once = wait_until_frame([dropped] {
    if (!*dropped) {
      *dropped = true;
      current_server->close_connection(0, /*abrupt=*/true);
    }
    return current_server->connections().size() >= 2;
  });
  std::vector<FramePtr> frames{std::make_shared<LLMFullResponseStartFrame>(),
                               std::make_shared<LLMTextFrame>("First sentence. Next "),
                               wait_messages("First sentence"),
                               quiet(),  // the audio for the first sentence arrives
                               drop_once,
                               quiet(),  // the reconnect finishes
                               std::make_shared<LLMTextFrame>("Second sentence. "),
                               std::make_shared<LLMFullResponseEndFrame>(),
                               wait_messages("Second sentence")};
  auto seen = observe({}, frames);
  BOOST_REQUIRE_GE(seen.connections.size(), 2u);
  auto context_of = [](const MockWebsocketConnection& c, const std::string& text) {
    for (auto& m : c.messages) {
      auto msg = parse_message(m);
      auto* t = msg.if_contains("text");
      if (t && t->is_string() && t->as_string().find(text) != std::string::npos)
        return std::string(msg.at("context_id").as_string());
    }
    return std::string();
  };
  auto first = context_of(seen.connections[0], "First sentence");
  auto second = context_of(seen.connections[1], "Second sentence");
  BOOST_TEST(!first.empty());
  BOOST_TEST(!second.empty());
  BOOST_TEST(first != second);
  // The audio received before the drop still played.
  bool audio_played = false;
  for (auto& f : seen.result.down) audio_played = audio_played || is<TTSAudioRawFrame>(f);
  BOOST_TEST(audio_played);
}

BOOST_AUTO_TEST_SUITE_END()
