// Live check of word placement against the real ElevenLabs: one word frame per spoken word, in order,
// placed in the audio where the word starts. Skipped unless ELEVENLABS_API_KEY is set in the environment
// (optional ELEVENLABS_VOICE_ID).
#include <boost/test/unit_test.hpp>
#include <cstdlib>
#include <sstream>

#include "pipecat/services/elevenlabs/tts.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v && *v ? v : fallback;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(live_elevenlabs_words)

BOOST_AUTO_TEST_CASE(spoken_words_arrive_in_order_between_the_audio) {
  if (env("ELEVENLABS_API_KEY").empty()) {
    BOOST_TEST_MESSAGE("ELEVENLABS_API_KEY not set; live test skipped");
    return;
  }
  const std::string sentence = "Hello there, this is a test of the speech pipeline.";
  ElevenLabsTTSOptions options;
  options.api_key = env("ELEVENLABS_API_KEY");
  options.voice_id = env("ELEVENLABS_VOICE_ID", "21m00Tcm4TlvDq8ikWAM");
  options.connect_on_start = false;
  auto tts = std::make_shared<ElevenLabsTTSService>(std::move(options));
  RunTestOptions run;
  run.frames_to_send = {std::make_shared<TTSSpeakFrame>(sentence), std::make_shared<SleepFrame>(5.0)};
  auto r = run_sync(run_test(tts, std::move(run)));

  std::vector<std::string> words;
  size_t audio_before_first = 0, audio_between = 0, audio_total = 0;
  for (auto& f : r.down) {
    if (auto* a = frame_cast<TTSAudioRawFrame>(f)) {
      audio_total += a->audio.size();
      (words.empty() ? audio_before_first : audio_between) += a->audio.size();
    } else if (auto* t = frame_cast<TTSTextFrame>(f); t && t->text_type == "word") {
      words.push_back(t->text);
    }
  }
  std::vector<std::string> expected;
  std::istringstream in(sentence);
  for (std::string w; in >> w;) expected.push_back(w);

  for (auto& f : r.up)
    if (auto* e = frame_cast<ErrorFrame>(f)) BOOST_ERROR("ElevenLabs error: " << e->error);
  BOOST_TEST(words == expected, boost::test_tools::per_element());
  BOOST_TEST(audio_total > 16000);
  // Words are placed as they start, not all ahead of or behind the audio.
  BOOST_TEST(audio_between > 0);
}

BOOST_AUTO_TEST_SUITE_END()
