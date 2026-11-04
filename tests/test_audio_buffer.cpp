#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/processors/audio/audio_buffer_processor.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;

namespace {

constexpr int RATE = 16000;
constexpr int FRAME_SAMPLES = 160;  // 10 ms

std::string pcm(int16_t value, int samples = FRAME_SAMPLES) {
  std::string out(static_cast<size_t>(samples) * 2, '\0');
  for (int i = 0; i < samples; ++i) std::memcpy(out.data() + 2 * i, &value, 2);
  return out;
}

int16_t sample(const std::string& pcm_data, size_t i) {
  int16_t s;
  std::memcpy(&s, pcm_data.data() + 2 * i, 2);
  return s;
}

/// Counts the samples of `value` in `pcm_data`, starting at sample `from` for `count` samples.
size_t count_value(const std::string& pcm_data, int16_t value, size_t from, size_t count) {
  size_t n = 0;
  for (size_t i = from; i < from + count; ++i) n += sample(pcm_data, i) == value;
  return n;
}

// Input audio and the speaking frames are system frames, output audio is a data frame: system
// frames overtake queued data frames, so tests that need an order put a short pause between sides.
// The pauses stay well under the 200 ms that would insert a silence gap.
FramePtr user_audio(int16_t value, int rate = RATE, int samples = FRAME_SAMPLES) {
  return std::make_shared<InputAudioRawFrame>(pcm(value, samples), rate, 1);
}
FramePtr bot_audio(int16_t value) { return std::make_shared<OutputAudioRawFrame>(pcm(value), RATE, 1); }
FramePtr sleep_frame() { return std::make_shared<SleepFrame>(0.03); }

void add(std::vector<FramePtr>& frames, int count, const std::function<FramePtr()>& make) {
  for (int i = 0; i < count; ++i) frames.push_back(make());
}

struct Recorded {
  std::vector<std::string> merged;
  std::vector<int> merged_channels;
  std::vector<std::pair<std::string, std::string>> tracks;
  std::vector<std::string> user_turns, bot_turns;
  std::vector<int> turn_channels;
  int started = 0, stopped = 0;
};

void attach(AudioBufferProcessor& p, Recorded& r) {
  p.add_event_handler("on_audio_data", [&r](std::string audio, int, int channels) {
    r.merged.push_back(std::move(audio));
    r.merged_channels.push_back(channels);
  });
  p.add_event_handler("on_track_audio_data", [&r](std::string user, std::string bot, int, int) {
    r.tracks.emplace_back(std::move(user), std::move(bot));
  });
  p.add_event_handler("on_user_turn_audio_data", [&r](std::string audio, int, int channels) {
    r.user_turns.push_back(std::move(audio));
    r.turn_channels.push_back(channels);
  });
  p.add_event_handler("on_bot_turn_audio_data", [&r](std::string audio, int, int channels) {
    r.bot_turns.push_back(std::move(audio));
    r.turn_channels.push_back(channels);
  });
  p.add_event_handler("on_recording_started", [&r]() { ++r.started; });
  p.add_event_handler("on_recording_stopped", [&r]() { ++r.stopped; });
}

AudioBufferProcessorOptions options(int channels = 1, bool auto_start = true) {
  AudioBufferProcessorOptions o;
  o.sample_rate = RATE;
  o.num_channels = channels;
  o.auto_start_recording = auto_start;
  return o;
}

/// Runs `frames` through a processor made from `o`; fills `recorded` and returns what came out.
RunTestResult run(AudioBufferProcessorOptions o, std::vector<FramePtr> frames, Recorded& recorded) {
  auto p = std::make_shared<AudioBufferProcessor>(std::move(o));
  attach(*p, recorded);
  return run_sync(run_test(p, {.frames_to_send = std::move(frames)}));
}

}  // namespace

BOOST_AUTO_TEST_SUITE(audio_buffer)

BOOST_AUTO_TEST_CASE(stereo_has_the_user_on_the_left_and_the_bot_on_the_right_in_step) {
  std::vector<FramePtr> frames;
  add(frames, 4, [] { return user_audio(1000); });
  frames.push_back(sleep_frame());
  add(frames, 4, [] { return bot_audio(2000); });
  Recorded r;
  run(options(2), frames, r);

  // Each user frame first brings the bot track up to the user's position, so after four frames the
  // bot track is one frame behind (480 samples) and its first frame lands on the user's last one.
  // User audio fills [0, 640); bot audio fills [480, 1120).
  BOOST_REQUIRE_EQUAL(r.merged.size(), 1u);
  BOOST_TEST(r.merged_channels[0] == 2);
  auto& audio = r.merged[0];
  BOOST_REQUIRE_EQUAL(audio.size(), 1120u * 4);
  for (size_t i = 0; i < 1120; ++i) {
    int left = i < 640 ? 1000 : 0;
    int right = i >= 480 ? 2000 : 0;
    BOOST_REQUIRE_EQUAL(sample(audio, 2 * i), left);
    BOOST_REQUIRE_EQUAL(sample(audio, 2 * i + 1), right);
  }
}

BOOST_AUTO_TEST_CASE(mono_mixes_overlapping_speech_by_adding_the_samples) {
  std::vector<FramePtr> frames;
  frames.push_back(std::make_shared<UserStartedSpeakingFrame>());
  frames.push_back(std::make_shared<BotStartedSpeakingFrame>());
  frames.push_back(sleep_frame());
  add(frames, 3, [] { return user_audio(1000); });
  frames.push_back(sleep_frame());
  add(frames, 3, [] { return bot_audio(2000); });
  Recorded r;
  run(options(1), frames, r);

  BOOST_REQUIRE_EQUAL(r.merged.size(), 1u);
  BOOST_TEST(r.merged_channels[0] == 1);
  auto& audio = r.merged[0];
  BOOST_REQUIRE_EQUAL(audio.size(), 3u * FRAME_SAMPLES * 2);
  BOOST_TEST(count_value(audio, 3000, 0, 3 * FRAME_SAMPLES) == 3u * FRAME_SAMPLES);
}

BOOST_AUTO_TEST_CASE(tracks_are_reported_separately_and_equally_long) {
  std::vector<FramePtr> frames;
  add(frames, 3, [] { return user_audio(1000); });
  frames.push_back(sleep_frame());
  add(frames, 3, [] { return bot_audio(2000); });
  Recorded r;
  run(options(2), frames, r);

  // The user's three frames fill [0, 480). The bot track was padded to 320 by the user's frames, so
  // its three frames fill [320, 800); the user track is padded with silence to the same length.
  BOOST_REQUIRE_EQUAL(r.tracks.size(), 1u);
  auto& [user, bot] = r.tracks[0];
  BOOST_REQUIRE_EQUAL(user.size(), 800u * 2);
  BOOST_REQUIRE_EQUAL(bot.size(), 800u * 2);
  BOOST_TEST(count_value(user, 1000, 0, 480) == 480u);
  BOOST_TEST(count_value(user, 0, 480, 320) == 320u);
  BOOST_TEST(count_value(bot, 0, 0, 320) == 320u);
  BOOST_TEST(count_value(bot, 2000, 320, 480) == 480u);
}

BOOST_AUTO_TEST_CASE(the_buffer_size_emits_in_chunks_and_the_rest_at_the_end) {
  auto o = options(1);
  o.buffer_size = 10 * FRAME_SAMPLES * 2;  // ten frames
  std::vector<FramePtr> frames;
  add(frames, 25, [] { return user_audio(1000); });
  Recorded r;
  run(o, frames, r);

  std::vector<size_t> sizes;
  for (auto& m : r.merged) sizes.push_back(m.size());
  std::ranges::sort(sizes, std::greater<>());
  std::vector<size_t> expected{3200u, 3200u, 1600u};
  BOOST_TEST(sizes == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(nothing_before_start_recording_is_kept_and_start_and_stop_are_idempotent) {
  std::vector<FramePtr> frames;
  add(frames, 2, [] { return user_audio(1000); });
  frames.push_back(sleep_frame());
  frames.push_back(std::make_shared<AudioBufferStartRecordingFrame>());
  frames.push_back(sleep_frame());
  add(frames, 3, [] { return user_audio(2000); });
  frames.push_back(sleep_frame());
  frames.push_back(std::make_shared<AudioBufferStartRecordingFrame>());  // already recording
  frames.push_back(std::make_shared<AudioBufferStopRecordingFrame>());
  frames.push_back(sleep_frame());
  frames.push_back(std::make_shared<AudioBufferStopRecordingFrame>());  // already stopped
  frames.push_back(sleep_frame());
  Recorded r;
  run(options(1, false), frames, r);

  BOOST_TEST(r.started == 1);
  BOOST_TEST(r.stopped == 1);
  BOOST_REQUIRE_EQUAL(r.merged.size(), 1u);
  auto& audio = r.merged[0];
  BOOST_REQUIRE_EQUAL(audio.size(), 3u * FRAME_SAMPLES * 2);
  BOOST_TEST(count_value(audio, 2000, 0, 3 * FRAME_SAMPLES) == 3u * FRAME_SAMPLES);  // none of the earlier 1000s
}

BOOST_AUTO_TEST_CASE(auto_start_records_from_the_pipeline_start_and_stops_at_the_end) {
  Recorded r;
  run(options(1), {user_audio(1000)}, r);
  BOOST_TEST(r.started == 1);
  BOOST_TEST(r.stopped == 1);
  BOOST_TEST(r.merged.size() == 1u);

  Recorded idle;
  run(options(1, false), {user_audio(1000)}, idle);  // never started: nothing is recorded or emitted
  BOOST_TEST(idle.started == 0);
  BOOST_TEST(idle.stopped == 0);
  BOOST_TEST(idle.merged.empty());
}

BOOST_AUTO_TEST_CASE(turn_audio_ends_each_turn_with_that_turns_audio_and_up_to_a_second_before_it) {
  auto o = options(1);
  o.enable_turn_audio = true;
  std::vector<FramePtr> frames;
  add(frames, 5, [] { return user_audio(500); });  // before the turn, kept as lead-in
  frames.push_back(std::make_shared<UserStartedSpeakingFrame>());
  add(frames, 3, [] { return user_audio(1000); });
  frames.push_back(std::make_shared<UserStoppedSpeakingFrame>());
  frames.push_back(std::make_shared<BotStartedSpeakingFrame>());
  frames.push_back(sleep_frame());
  add(frames, 3, [] { return bot_audio(2000); });
  frames.push_back(sleep_frame());
  frames.push_back(std::make_shared<BotStoppedSpeakingFrame>());
  frames.push_back(sleep_frame());
  Recorded r;
  run(o, frames, r);

  BOOST_REQUIRE_EQUAL(r.user_turns.size(), 1u);
  BOOST_TEST(r.user_turns[0].size() == 8u * FRAME_SAMPLES * 2);
  BOOST_TEST(count_value(r.user_turns[0], 500, 0, 5 * FRAME_SAMPLES) == 5u * FRAME_SAMPLES);
  BOOST_TEST(count_value(r.user_turns[0], 1000, 5 * FRAME_SAMPLES, 3 * FRAME_SAMPLES) == 3u * FRAME_SAMPLES);
  BOOST_REQUIRE_EQUAL(r.bot_turns.size(), 1u);
  BOOST_TEST(r.bot_turns[0].size() == 3u * FRAME_SAMPLES * 2);
  BOOST_TEST(count_value(r.bot_turns[0], 2000, 0, 3 * FRAME_SAMPLES) == 3u * FRAME_SAMPLES);
  for (int channels : r.turn_channels) BOOST_TEST(channels == 1);
}

BOOST_AUTO_TEST_CASE(the_user_lead_in_is_trimmed_to_a_second_before_the_turn_starts) {
  auto o = options(1);
  o.enable_turn_audio = true;
  std::vector<FramePtr> frames;
  add(frames, 120, [] { return user_audio(500); });  // 1.2 s before the turn
  frames.push_back(std::make_shared<UserStartedSpeakingFrame>());
  add(frames, 3, [] { return user_audio(1000); });
  frames.push_back(std::make_shared<UserStoppedSpeakingFrame>());
  Recorded r;
  run(o, frames, r);
  BOOST_REQUIRE_EQUAL(r.user_turns.size(), 1u);
  // One second (32000 bytes) of lead-in plus the turn's three frames.
  BOOST_TEST(r.user_turns[0].size() == 32000u + 3u * FRAME_SAMPLES * 2);
  BOOST_TEST(count_value(r.user_turns[0], 1000, 16000, 3 * FRAME_SAMPLES) == 3u * FRAME_SAMPLES);
}

BOOST_AUTO_TEST_CASE(a_cancel_stops_the_recording_and_emits_what_was_buffered) {
  std::vector<FramePtr> frames;
  add(frames, 3, [] { return user_audio(1000); });
  frames.push_back(sleep_frame());
  frames.push_back(std::make_shared<CancelFrame>());
  auto p = std::make_shared<AudioBufferProcessor>(options(1));
  Recorded r;
  attach(*p, r);
  RunTestOptions run_options;
  run_options.frames_to_send = frames;
  run_options.send_end_frame = false;
  run_sync(run_test(p, std::move(run_options)));
  BOOST_TEST(r.merged.size() == 1u);
  BOOST_TEST(r.stopped == 1);
}

BOOST_AUTO_TEST_CASE(a_gap_in_the_microphone_audio_is_filled_with_silence) {
  std::vector<FramePtr> frames;
  frames.push_back(user_audio(1000));
  frames.push_back(std::make_shared<SleepFrame>(0.6));
  frames.push_back(user_audio(1000));
  Recorded r;
  run(options(1), frames, r);

  BOOST_REQUIRE_EQUAL(r.tracks.size(), 1u);
  auto& user = r.tracks[0].first;
  // Two frames of audio plus about the 0.6 s gap minus one frame (16-bit mono at 16 kHz: 32000 bytes/s).
  BOOST_TEST(user.size() > 2u * FRAME_SAMPLES * 2 + 16000);
  BOOST_TEST(user.size() < 2u * FRAME_SAMPLES * 2 + 24000);
  BOOST_TEST(count_value(user, 1000, 0, FRAME_SAMPLES) == static_cast<size_t>(FRAME_SAMPLES));
}

BOOST_AUTO_TEST_CASE(audio_is_resampled_to_the_recording_rate) {
  std::vector<FramePtr> frames;
  add(frames, 10, [] { return user_audio(1000, 8000, 160); });  // 20 ms each at 8 kHz
  Recorded r;
  run(options(1), frames, r);
  BOOST_REQUIRE_EQUAL(r.tracks.size(), 1u);
  // 3200 bytes at 8 kHz are 6400 at 16 kHz; the resampler holds back a few samples for its filter.
  BOOST_TEST(r.tracks[0].first.size() > 5600u);
  BOOST_TEST(r.tracks[0].first.size() <= 6400u);
}

BOOST_AUTO_TEST_CASE(frames_pass_through_unchanged_and_in_order) {
  auto a = user_audio(1000);
  auto b = user_audio(1100);
  auto c = bot_audio(2000);
  std::vector<FramePtr> frames{a, b, sleep_frame(), c};
  Recorded r;
  auto result = run(options(1), frames, r);
  std::vector<FramePtr> audio;
  for (auto& f : result.down)
    if (is<AudioRawFrame>(f) || frame_cast<AudioRawFrame>(f)) audio.push_back(f);
  std::vector<FramePtr> expected{a, b, c};
  BOOST_REQUIRE_EQUAL(audio.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) BOOST_CHECK(audio[i] == expected[i]);
}

BOOST_AUTO_TEST_SUITE_END()
