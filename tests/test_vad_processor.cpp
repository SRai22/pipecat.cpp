#include <boost/test/unit_test.hpp>

#include <cstring>

#include "pipecat/processors/audio/vad_processor.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;

namespace {

constexpr int RATE = 16000;
constexpr int CHUNK_SAMPLES = 512;  // one EnergyVADAnalyzer window at 16 kHz

std::string pcm(int16_t value, int samples = CHUNK_SAMPLES) {
  std::string out(static_cast<size_t>(samples) * 2, '\0');
  for (int i = 0; i < samples; ++i) std::memcpy(out.data() + 2 * i, &value, 2);
  return out;
}

std::shared_ptr<InputAudioRawFrame> chunk(int16_t value) {
  return std::make_shared<InputAudioRawFrame>(pcm(value), RATE, 1);
}

std::shared_ptr<VADProcessor> make_vad(double idle_timeout = 1.0) {
  // min_volume 0 so the synthetic tone counts; 0.1 s of hysteresis is 3 windows.
  VADParams params{.confidence = 0.5f, .start_secs = 0.1f, .stop_secs = 0.1f, .min_volume = 0.0f};
  return std::make_shared<VADProcessor>(std::make_shared<EnergyVADAnalyzer>(std::nullopt, params),
                                        VADProcessorOptions{.audio_idle_timeout = idle_timeout});
}

template <typename T>
std::vector<size_t> positions(const std::vector<FramePtr>& frames) {
  std::vector<size_t> out;
  for (size_t i = 0; i < frames.size(); ++i)
    if (is<T>(frames[i])) out.push_back(i);
  return out;
}

std::vector<FramePtr> speech_then_silence(int loud, int quiet) {
  std::vector<FramePtr> frames;
  for (int i = 0; i < loud; ++i) frames.push_back(chunk(12000));
  for (int i = 0; i < quiet; ++i) frames.push_back(chunk(0));
  return frames;
}

/// Rewrites input audio in place.
class AudioRewriter : public FrameProcessor {
 public:
  explicit AudioRewriter(int16_t value) : FrameProcessor({}, "AudioRewriter"), value_(value) {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* a = frame_cast<InputAudioRawFrame>(frame)) a->audio = pcm(value_, static_cast<int>(a->audio.size() / 2));
    co_await push_frame(frame, direction);
  }

 private:
  int16_t value_;
};

}  // namespace

BOOST_AUTO_TEST_SUITE(vad_processor)

BOOST_AUTO_TEST_CASE(broadcasts_start_activity_and_stop_both_ways) {
  auto frames = speech_then_silence(10, 10);
  auto r = run_sync(run_test(make_vad(), {.frames_to_send = frames}));

  for (auto* list : {&r.down, &r.up}) {
    auto started = positions<VADUserStartedSpeakingFrame>(*list);
    auto stopped = positions<VADUserStoppedSpeakingFrame>(*list);
    BOOST_REQUIRE_EQUAL(started.size(), 1u);
    BOOST_REQUIRE_EQUAL(stopped.size(), 1u);
    BOOST_CHECK_LT(started[0], stopped[0]);
    auto activity = positions<UserSpeakingFrame>(*list).size();
    BOOST_CHECK_GE(activity, 1u);
    BOOST_CHECK_LT(activity, 10u);  // throttled: far fewer than the 10 loud chunks
  }
  // The audio chunk that completes the start hysteresis is forwarded before the start frame it causes.
  auto first_started = positions<VADUserStartedSpeakingFrame>(r.down)[0];
  size_t audio_before = 0;
  for (size_t i = 0; i < first_started; ++i)
    if (is<InputAudioRawFrame>(r.down[i])) ++audio_before;
  BOOST_CHECK_EQUAL(audio_before, 3u);  // 0.1 s of start hysteresis = three 32 ms windows, one per chunk
  auto first = positions<VADUserStartedSpeakingFrame>(r.down)[0];
  auto* started = frame_cast<VADUserStartedSpeakingFrame>(r.down[first]);
  BOOST_CHECK_CLOSE(started->start_secs, 0.1, 1e-3);
}

BOOST_AUTO_TEST_CASE(forwards_the_same_audio_frame_objects_in_order) {
  auto frames = speech_then_silence(4, 4);
  auto r = run_sync(run_test(make_vad(), {.frames_to_send = frames}));
  std::vector<FramePtr> audio;
  for (auto& f : r.down)
    if (is<InputAudioRawFrame>(f)) audio.push_back(f);
  BOOST_REQUIRE_EQUAL(audio.size(), frames.size());
  for (size_t i = 0; i < frames.size(); ++i) BOOST_CHECK(audio[i] == frames[i]);
}

BOOST_AUTO_TEST_CASE(announces_vad_params_at_start_and_after_an_update) {
  VADParams updated{.confidence = 0.6f, .start_secs = 0.3f, .stop_secs = 0.5f, .min_volume = 0.1f};
  auto r = run_sync(run_test(make_vad(), {.frames_to_send = {std::make_shared<VADParamsUpdateFrame>(updated)}}));
  auto control = positions<SpeechControlParamsFrame>(r.down);
  BOOST_REQUIRE_EQUAL(control.size(), 2u);
  auto* first = frame_cast<SpeechControlParamsFrame>(r.down[control[0]]);
  auto* second = frame_cast<SpeechControlParamsFrame>(r.down[control[1]]);
  BOOST_REQUIRE(first->vad_params && second->vad_params);
  BOOST_CHECK_CLOSE(first->vad_params->stop_secs, 0.1, 1e-3);
  BOOST_CHECK_CLOSE(second->vad_params->stop_secs, 0.5, 1e-3);
  BOOST_CHECK_EQUAL(positions<SpeechControlParamsFrame>(r.up).size(), 2u);
}

BOOST_AUTO_TEST_CASE(hears_audio_rewritten_by_an_earlier_processor) {
  // Quiet input boosted in place ahead of the VAD is detected as speech...
  auto boosted =
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<AudioRewriter>(12000), make_vad()});
  auto quiet = speech_then_silence(0, 10);
  auto r = run_sync(run_test(boosted, {.frames_to_send = quiet}));
  BOOST_CHECK_EQUAL(positions<VADUserStartedSpeakingFrame>(r.down).size(), 1u);

  // ...and loud input silenced in place is not.
  auto gated = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<AudioRewriter>(0), make_vad()});
  auto loud = speech_then_silence(10, 0);
  auto r2 = run_sync(run_test(gated, {.frames_to_send = loud}));
  BOOST_CHECK_EQUAL(positions<VADUserStartedSpeakingFrame>(r2.down).size(), 0u);
}

BOOST_AUTO_TEST_CASE(forces_a_stop_when_audio_stops_mid_speech) {
  auto frames = speech_then_silence(10, 0);
  frames.push_back(std::make_shared<SleepFrame>(0.8));
  auto r = run_sync(run_test(make_vad(0.2), {.frames_to_send = frames}));
  auto started = positions<VADUserStartedSpeakingFrame>(r.down);
  auto stopped = positions<VADUserStoppedSpeakingFrame>(r.down);
  BOOST_REQUIRE_EQUAL(started.size(), 1u);
  BOOST_REQUIRE_EQUAL(stopped.size(), 1u);
  BOOST_CHECK_LT(started[0], stopped[0]);
}

BOOST_AUTO_TEST_CASE(no_forced_stop_when_the_idle_timeout_is_disabled) {
  auto frames = speech_then_silence(10, 0);
  frames.push_back(std::make_shared<SleepFrame>(0.5));
  auto r = run_sync(run_test(make_vad(0), {.frames_to_send = frames}));
  BOOST_CHECK_EQUAL(positions<VADUserStartedSpeakingFrame>(r.down).size(), 1u);
  BOOST_CHECK_EQUAL(positions<VADUserStoppedSpeakingFrame>(r.down).size(), 0u);
}

BOOST_AUTO_TEST_SUITE_END()
