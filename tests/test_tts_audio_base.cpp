// TTS audio base: resampling the provider's audio, holding frames while audio contexts are open, and the
// speech segment buffer.
#include <boost/test/unit_test.hpp>

#include "pipecat/audio/speech_segment_buffer.hpp"
#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Synthesizes by appending `chunks` of audio at `provider_rate`, after `delay` seconds; records when it ran.
class RateTTS : public TTSService {
 public:
  RateTTS(TTSServiceOptions options, int provider_rate)
      : TTSService(json::object{}, [&] {
          options.stop_frame_timeout_s = 0.2;
          return std::move(options);
        }(), "RateTTS"),
        provider_rate_(provider_rate) {}
  std::vector<std::string> events;
  double delay = 0;
  int chunks = 3;

  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override {
    events.push_back("start " + text);
    // With a delay the audio comes from a task of its own, as from a streaming provider's receive loop.
    if (delay > 0) {
      tasks_.push_back(create_task(deliver(text, context_id), "deliver"));
      co_return;
    }
    co_await deliver(text, context_id);
  }
  Awaitable<void> flush_audio(const std::string& context_id) override {
    if (delay <= 0) co_await TTSService::flush_audio(context_id);  // otherwise deliver() ends the context
  }

 private:
  Awaitable<void> deliver(std::string text, std::string context_id) {
    if (delay > 0) co_await sleep(Seconds(delay));
    for (int i = 0; i < chunks; ++i)
      co_await append_to_audio_context(
          context_id, std::make_shared<TTSAudioRawFrame>(std::string(1600, ''), provider_rate_, 1, context_id));
    events.push_back("done " + text);
    if (delay > 0) co_await remove_audio_context(context_id);
  }

  int provider_rate_;
  std::vector<Task> tasks_;
};

/// Reports `words` for a context, then 3200 bytes (0.1 s at 16 kHz) of audio twice.
class WordTTS : public TTSService {
 public:
  WordTTS() : TTSService(json::object{}, TTSServiceOptions{.sample_rate = 16000, .stop_frame_timeout_s = 0.2}, "WordTTS") {}
  std::vector<WordTime> words;

  Awaitable<void> run_tts(const std::string&, const std::string& context_id) override {
    co_await add_word_timestamps(context_id, words);
    for (int i = 0; i < 2; ++i)
      co_await append_to_audio_context(
          context_id, std::make_shared<TTSAudioRawFrame>(std::string(3200, 'a'), 16000, 1, context_id));
  }
};

std::vector<FramePtr> response(std::string text) {
  return {std::make_shared<LLMFullResponseStartFrame>(), std::make_shared<LLMTextFrame>(std::move(text)),
          std::make_shared<LLMFullResponseEndFrame>()};
}

}  // namespace

BOOST_AUTO_TEST_SUITE(tts_audio_base)

BOOST_AUTO_TEST_CASE(provider_audio_at_another_rate_is_resampled_to_the_service_rate) {
  auto tts = std::make_shared<RateTTS>(TTSServiceOptions{.sample_rate = 16000}, 8000);
  auto frames = response("Hello.");
  frames.push_back(std::make_shared<SleepFrame>(0.5));
  auto r = run_sync(run_test(tts, {.frames_to_send = std::move(frames)}));
  size_t bytes = 0;
  for (auto& f : r.down)
    if (auto* a = frame_cast<TTSAudioRawFrame>(f)) {
      BOOST_TEST(a->sample_rate == 16000);
      BOOST_TEST(a->num_frames == static_cast<int>(a->audio.size() / 2));
      bytes += a->audio.size();
    }
  // 3 x 1600 bytes at 8 kHz is about twice that at 16 kHz, with the filter's tail flushed.
  BOOST_TEST(bytes > 8000);
  BOOST_TEST(bytes < 10400);
}

BOOST_AUTO_TEST_CASE(audio_at_the_service_rate_is_left_alone) {
  auto tts = std::make_shared<RateTTS>(TTSServiceOptions{.sample_rate = 16000}, 16000);
  auto frames = response("Hello.");
  frames.push_back(std::make_shared<SleepFrame>(0.5));
  auto r = run_sync(run_test(tts, {.frames_to_send = std::move(frames)}));
  size_t bytes = 0;
  for (auto& f : r.down)
    if (auto* a = frame_cast<TTSAudioRawFrame>(f)) bytes += a->audio.size();
  BOOST_TEST(bytes == 4800u);
}

BOOST_AUTO_TEST_CASE(frames_wait_for_open_audio_contexts_when_paused) {
  auto run = [](bool pause) {
    auto tts = std::make_shared<RateTTS>(TTSServiceOptions{.sample_rate = 16000, .pause_frame_processing = pause}, 16000);
    tts->delay = 0.1;
    auto frames = response("One.");
    auto second = response("Two.");
    frames.insert(frames.end(), second.begin(), second.end());
    frames.push_back(std::make_shared<SleepFrame>(1.5));
    run_sync(run_test(tts, {.frames_to_send = std::move(frames)}));
    return tts->events;
  };
  using Events = std::vector<std::string>;
  BOOST_TEST(run(true) == (Events{"start One.", "done One.", "start Two.", "done Two."}));
  // Without the hold the second response is synthesized while the first is still being produced.
  auto free_run = run(false);
  BOOST_TEST(free_run.size() == 4u);
  BOOST_TEST(free_run[1] == "start Two.");
}

BOOST_AUTO_TEST_CASE(speech_segment_buffer_keeps_pre_speech_audio_and_the_whole_segment) {
  SpeechSegmentBuffer buffer(1.0);
  buffer.set_sample_rate(100);  // 200 bytes per second
  buffer.append(std::string(300, 'a'));
  BOOST_TEST(buffer.size() == 200u);
  buffer.start();
  buffer.append(std::string(500, 'b'));
  BOOST_TEST(buffer.size() == 700u);
  BOOST_TEST(buffer.stop().size() == 700u);
  BOOST_TEST(buffer.size() == 0u);
}

BOOST_AUTO_TEST_CASE(speech_segment_buffer_caps_a_segment_at_max_secs) {
  SpeechSegmentBuffer buffer(1.0, 2.0);
  buffer.set_sample_rate(100);
  buffer.start();
  buffer.append(std::string(300, 'a'));
  buffer.append(std::string(300, 'b'));
  auto segment = buffer.stop();
  BOOST_TEST(segment.size() == 400u);
  BOOST_TEST(segment.back() == 'b');
  BOOST_TEST(segment.front() == 'a');  // the last 2 s: 100 bytes of a, then the b
}

BOOST_AUTO_TEST_CASE(reported_words_are_placed_in_the_audio_where_they_start) {
  auto tts = std::make_shared<WordTTS>();
  tts->words = {{"one", 0.0}, {"two", 0.05}, {"three", 0.15}, {"four", 5.0}};
  auto frames = response("Hello.");
  frames.push_back(std::make_shared<SleepFrame>(0.5));
  auto r = run_sync(run_test(tts, {.frames_to_send = std::move(frames)}));
  std::string seen;  // words by name, audio by the bytes between them
  size_t gap = 0;
  for (auto& f : r.down) {
    if (auto* a = frame_cast<TTSAudioRawFrame>(f)) gap += a->audio.size();
    if (auto* t = frame_cast<TTSTextFrame>(f); t && t->text_type == "word") {
      seen += std::to_string(gap) + ":" + t->text + " ";
      gap = 0;
    }
  }
  // 0.05 s is 1600 bytes, 0.15 s is 4800; a word after the audio ends goes in at the end (3200 left of 6400).
  BOOST_TEST(seen == "0:one 1600:two 3200:three 1600:four ");
  BOOST_TEST(gap == 0);
}

BOOST_AUTO_TEST_SUITE_END()
