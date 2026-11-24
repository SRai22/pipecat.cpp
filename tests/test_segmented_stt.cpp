#include <boost/test/unit_test.hpp>

#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "pipecat/services/segmented_stt_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;

namespace {

constexpr int RATE = 16000;
constexpr size_t CHUNK_BYTES = 3200;  // 100 ms of 16-bit mono audio at 16 kHz

/// Tells the mock to discard its buffered segment (a system frame, so it arrives in order).
struct DiscardCommandFrame : SystemFrame {
  PIPECAT_FRAME_INLINE(DiscardCommandFrame)
};

/// Records each segment it is given and answers with a transcript, optionally late or failing.
class MockSegmentedSTT : public SegmentedSTTService {
 public:
  explicit MockSegmentedSTT(bool wav = true, double delay_secs = 0, bool fail_first = false,
                            std::optional<int> sample_rate = std::nullopt)
      : SegmentedSTTService(boost::json::object{}, STTServiceOptions{.sample_rate = sample_rate}, "MockSegmentedSTT"),
        wav_(wav),
        delay_secs_(delay_secs),
        fail_first_(fail_first) {
    set_trailing_silence_secs(0);  // exact segment sizes; the silence has a test of its own
  }

  bool wants_wav_segments() const override { return wav_; }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await SegmentedSTTService::process_frame(frame, direction);
    if (is<DiscardCommandFrame>(frame)) discard_segment();
  }

  Awaitable<void> run_segment(std::string audio) override {
    segments.push_back(audio);
    if (delay_secs_ > 0) co_await sleep(Seconds(delay_secs_));
    if (fail_first_ && segments.size() == 1) throw std::runtime_error("boom");
    if (!push_transcript) co_return;
    co_await push_transcription("segment " + std::to_string(segments.size()), std::string("en"));
  }

  std::vector<std::string> segments;
  bool push_transcript = true;

 private:
  bool wav_;
  double delay_secs_;
  bool fail_first_;
};

FramePtr audio(int value) {
  return std::make_shared<InputAudioRawFrame>(std::string(CHUNK_BYTES, static_cast<char>(value)), RATE, 1);
}
FramePtr short_sleep() { return std::make_shared<SleepFrame>(0.1); }
FramePtr started() { return std::make_shared<VADUserStartedSpeakingFrame>(0.2); }
FramePtr stopped() { return std::make_shared<VADUserStoppedSpeakingFrame>(0.2); }

uint32_t le32(const std::string& s, size_t at) {
  uint32_t v;
  std::memcpy(&v, s.data() + at, 4);
  return v;
}

std::vector<TranscriptionFrame*> transcripts(const std::vector<FramePtr>& frames) {
  std::vector<TranscriptionFrame*> out;
  for (auto& f : frames)
    if (auto* t = frame_cast<TranscriptionFrame>(f)) out.push_back(t);
  return out;
}

size_t index_of(const std::vector<FramePtr>& frames, const std::function<bool(const FramePtr&)>& test) {
  for (size_t i = 0; i < frames.size(); ++i)
    if (test(frames[i])) return i;
  return frames.size();
}

}  // namespace

BOOST_AUTO_TEST_SUITE(segmented_stt)

BOOST_AUTO_TEST_CASE(segment_is_a_wav_with_one_second_of_preroll_and_the_speech) {
  auto stt = std::make_shared<MockSegmentedSTT>();
  std::vector<FramePtr> frames;
  for (int i = 1; i <= 25; ++i) frames.push_back(audio(i));  // 2.5 s of silence before the speech
  frames.push_back(started());
  for (int i = 100; i < 105; ++i) frames.push_back(audio(i));
  frames.push_back(stopped());
  auto r = run_sync(run_test(stt, {.frames_to_send = frames}));

  BOOST_REQUIRE_EQUAL(stt->segments.size(), 1u);
  auto& seg = stt->segments[0];
  BOOST_REQUIRE_EQUAL(seg.size(), 44u + 32000u + 5 * CHUNK_BYTES);
  BOOST_TEST(seg.substr(0, 4) == "RIFF");
  BOOST_TEST(seg.substr(8, 4) == "WAVE");
  BOOST_TEST(le32(seg, 24) == static_cast<uint32_t>(RATE));
  BOOST_TEST(le32(seg, 40) == 32000u + 5 * CHUNK_BYTES);
  BOOST_TEST(static_cast<int>(static_cast<unsigned char>(seg[44])) == 16);  // oldest frame still inside the 1 s
  BOOST_TEST(static_cast<int>(static_cast<unsigned char>(seg.back())) == 104);

  auto t = transcripts(r.down);
  BOOST_REQUIRE_EQUAL(t.size(), 1u);
  BOOST_TEST(t[0]->text == "segment 1");
  BOOST_TEST(t[0]->finalized);
  BOOST_REQUIRE(t[0]->language.has_value());
  BOOST_TEST(*t[0]->language == "en");
}

BOOST_AUTO_TEST_CASE(the_stop_frame_is_forwarded_before_the_transcript) {
  auto stt = std::make_shared<MockSegmentedSTT>(true, 0.2);
  auto r = run_sync(run_test(stt, {.frames_to_send = {started(), audio(1), audio(2), stopped()}}));
  auto stop_at = index_of(r.down, frame_type<VADUserStoppedSpeakingFrame>());
  auto transcript_at = index_of(r.down, frame_type<TranscriptionFrame>());
  BOOST_REQUIRE_LT(stop_at, r.down.size());
  BOOST_REQUIRE_LT(transcript_at, r.down.size());
  BOOST_TEST(stop_at < transcript_at);
}

BOOST_AUTO_TEST_CASE(raw_pcm_when_the_service_does_not_want_wav) {
  auto stt = std::make_shared<MockSegmentedSTT>(false);
  run_sync(run_test(stt, {.frames_to_send = {started(), audio(7), audio(8), stopped()}}));
  BOOST_REQUIRE_EQUAL(stt->segments.size(), 1u);
  BOOST_TEST(stt->segments[0].size() == 2 * CHUNK_BYTES);
  BOOST_TEST(stt->segments[0].substr(0, 4) != "RIFF");
}

BOOST_AUTO_TEST_CASE(each_segment_starts_with_a_clean_buffer) {
  auto stt = std::make_shared<MockSegmentedSTT>();
  auto r = run_sync(run_test(
      stt, {.frames_to_send = {started(), audio(1), audio(2), stopped(), started(), audio(3), audio(4), stopped()}}));
  BOOST_REQUIRE_EQUAL(stt->segments.size(), 2u);
  BOOST_TEST(stt->segments[0].size() == 44 + 2 * CHUNK_BYTES);
  BOOST_TEST(stt->segments[1].size() == 44 + 2 * CHUNK_BYTES);
  BOOST_TEST(transcripts(r.down).size() == 2u);
}

BOOST_AUTO_TEST_CASE(discard_drops_the_buffered_audio_and_an_empty_segment_is_not_transcribed) {
  auto stt = std::make_shared<MockSegmentedSTT>();
  auto r = run_sync(run_test(stt, {.frames_to_send = {started(), audio(1), std::make_shared<DiscardCommandFrame>(),
                                                      stopped()}}));
  BOOST_TEST(stt->segments.empty());
  BOOST_TEST(transcripts(r.down).empty());

  // The next utterance carries none of the discarded audio.
  auto stt2 = std::make_shared<MockSegmentedSTT>();
  run_sync(run_test(stt2, {.frames_to_send = {started(), audio(1), std::make_shared<DiscardCommandFrame>(), started(),
                                              audio(9), stopped()}}));
  BOOST_REQUIRE_EQUAL(stt2->segments.size(), 1u);
  BOOST_TEST(stt2->segments[0].size() == 44 + CHUNK_BYTES);
  BOOST_TEST(static_cast<int>(static_cast<unsigned char>(stt2->segments[0].back())) == 9);
}

BOOST_AUTO_TEST_CASE(a_failing_segment_pushes_a_non_fatal_error_and_the_next_one_still_works) {
  auto stt = std::make_shared<MockSegmentedSTT>(true, 0, true);
  auto r = run_sync(run_test(
      stt, {.frames_to_send = {started(), audio(1), stopped(), started(), audio(2), stopped()}}));
  BOOST_REQUIRE_EQUAL(stt->segments.size(), 2u);
  auto t = transcripts(r.down);
  BOOST_REQUIRE_EQUAL(t.size(), 1u);
  BOOST_TEST(t[0]->text == "segment 2");
  size_t errors = 0;
  for (auto& f : r.up)
    if (auto* e = frame_cast<ErrorFrame>(f)) {
      ++errors;
      BOOST_TEST(!e->fatal);
    }
  BOOST_TEST(errors == 1u);
}

BOOST_AUTO_TEST_CASE(a_segment_without_a_transcript_leaves_no_timer_behind) {
  // The p99 timer started at the speech stop is cancelled when the service pushes nothing
  // (otherwise it is still pending at shutdown and the task manager complains).
  auto stt = std::make_shared<MockSegmentedSTT>();
  stt->push_transcript = false;
  auto r = run_sync(run_test(stt, {.frames_to_send = {started(), audio(1), stopped(), short_sleep()}}));
  BOOST_TEST(stt->segments.size() == 1u);
  BOOST_TEST(transcripts(r.down).empty());
}

BOOST_AUTO_TEST_CASE(a_segment_is_padded_with_trailing_silence) {
  auto stt = std::make_shared<MockSegmentedSTT>();
  stt->set_trailing_silence_secs(0.5);
  run_sync(run_test(stt, {.frames_to_send = {started(), audio(7), stopped()}}));
  BOOST_REQUIRE_EQUAL(stt->segments.size(), 1u);
  auto& seg = stt->segments[0];
  BOOST_REQUIRE_EQUAL(seg.size(), 44u + CHUNK_BYTES + 16000u);
  BOOST_TEST(static_cast<int>(static_cast<unsigned char>(seg[44 + CHUNK_BYTES - 1])) == 7);
  BOOST_TEST(static_cast<int>(static_cast<unsigned char>(seg.back())) == 0);
}

BOOST_AUTO_TEST_CASE(a_slow_segment_does_not_hold_up_the_frames_behind_it) {
  auto stt = std::make_shared<MockSegmentedSTT>(true, 0.3);
  auto r = run_sync(run_test(stt, {.frames_to_send = {started(), audio(1), stopped(), std::make_shared<SleepFrame>(0.05),
                                                      std::make_shared<TextFrame>("marker")}}));
  auto marker_at = index_of(r.down, [](const FramePtr& f) { return is<TextFrame>(f) && !is<TranscriptionFrame>(f); });
  auto transcript_at = index_of(r.down, frame_type<TranscriptionFrame>());
  BOOST_REQUIRE_LT(marker_at, r.down.size());
  BOOST_REQUIRE_LT(transcript_at, r.down.size());
  BOOST_TEST(marker_at < transcript_at);
}

BOOST_AUTO_TEST_CASE(queued_segments_are_transcribed_in_order_and_before_the_service_stops) {
  auto stt = std::make_shared<MockSegmentedSTT>(true, 0.2);
  auto r = run_sync(run_test(
      stt, {.frames_to_send = {started(), audio(1), stopped(), started(), audio(2), stopped()}}));
  auto t = transcripts(r.down);
  BOOST_REQUIRE_EQUAL(t.size(), 2u);
  BOOST_TEST(t[0]->text == "segment 1");
  BOOST_TEST(t[1]->text == "segment 2");
}

BOOST_AUTO_TEST_CASE(a_transcript_is_not_finalized_once_the_user_speaks_again) {
  auto stt = std::make_shared<MockSegmentedSTT>(true, 0.3);
  auto r = run_sync(run_test(stt, {.frames_to_send = {started(), audio(1), stopped(), std::make_shared<SleepFrame>(0.05),
                                                      started(), audio(2)}}));
  auto t = transcripts(r.down);
  BOOST_REQUIRE_EQUAL(t.size(), 1u);
  BOOST_TEST(!t[0]->finalized);
}

BOOST_AUTO_TEST_CASE(audio_is_resampled_to_the_service_rate) {
  auto stt = std::make_shared<MockSegmentedSTT>(true, 0, false, 8000);
  run_sync(run_test(stt, {.frames_to_send = {started(), audio(1), audio(1), audio(1), stopped()}}));
  BOOST_REQUIRE_EQUAL(stt->segments.size(), 1u);
  auto& seg = stt->segments[0];
  BOOST_TEST(le32(seg, 24) == 8000u);
  // 300 ms at 8 kHz is 4800 bytes; the filter's edge may trim a few samples.
  BOOST_TEST((seg.size() - 44 > 4600u && seg.size() - 44 <= 4800u));
}

BOOST_AUTO_TEST_SUITE_END()
