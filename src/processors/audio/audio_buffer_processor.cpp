#include "pipecat/processors/audio/audio_buffer_processor.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "pipecat/clocks/clocks.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

double monotonic_secs() { return monotonic_ns() / 1e9; }

/// Gaps shorter than this are normal jitter between frames.
constexpr double SILENCE_GAP_THRESHOLD_SECS = 0.2;

int16_t sample_at(const std::string& pcm, size_t i) {
  int16_t s;
  std::memcpy(&s, pcm.data() + 2 * i, 2);
  return s;
}

/// Adds two 16-bit streams sample by sample, the shorter zero-padded, clipping to the 16-bit range.
std::string mix_audio(const std::string& a, const std::string& b) {
  size_t n = std::max(a.size(), b.size()) / 2;
  std::string out(n * 2, '\0');
  for (size_t i = 0; i < n; ++i) {
    int sum = (2 * i + 1 < a.size() ? sample_at(a, i) : 0) + (2 * i + 1 < b.size() ? sample_at(b, i) : 0);
    auto clipped = static_cast<int16_t>(std::clamp(sum, -32768, 32767));
    std::memcpy(out.data() + 2 * i, &clipped, 2);
  }
  return out;
}

/// Interleaves two mono 16-bit streams as left and right, truncated to the shorter.
std::string interleave_stereo_audio(const std::string& left, const std::string& right) {
  size_t n = std::min(left.size(), right.size()) / 2;
  std::string out(n * 4, '\0');
  for (size_t i = 0; i < n; ++i) {
    std::memcpy(out.data() + 4 * i, left.data() + 2 * i, 2);
    std::memcpy(out.data() + 4 * i + 2, right.data() + 2 * i, 2);
  }
  return out;
}

void pad_to(std::string& buffer, size_t size) {
  if (buffer.size() < size) buffer.append(size - buffer.size(), '\0');
}

}  // namespace

AudioBufferProcessor::AudioBufferProcessor(AudioBufferProcessorOptions options)
    : FrameProcessor({.name = options.name}, "AudioBufferProcessor"), options_(std::move(options)) {
  register_event_handler("on_audio_data");
  register_event_handler("on_track_audio_data");
  register_event_handler("on_user_turn_audio_data");
  register_event_handler("on_bot_turn_audio_data");
  register_event_handler("on_recording_started");
  register_event_handler("on_recording_stopped");
}

std::string AudioBufferProcessor::merge_audio_buffers() const {
  if (options_.num_channels == 1) return mix_audio(user_audio_, bot_audio_);
  if (options_.num_channels == 2) return interleave_stereo_audio(user_audio_, bot_audio_);
  return {};
}

Awaitable<void> AudioBufferProcessor::start_recording() {
  if (recording_) co_return;
  recording_ = true;
  reset_recording();
  input_resampler_.reset();
  output_resampler_.reset();
  co_await call_event_handler("on_recording_started");
}

Awaitable<void> AudioBufferProcessor::stop_recording() {
  if (!recording_) co_return;
  co_await emit_audio_data();
  reset_recording();
  recording_ = false;
  co_await call_event_handler("on_recording_stopped");
}

Awaitable<void> AudioBufferProcessor::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  if (auto* start = frame_cast<StartFrame>(frame)) {
    sample_rate_ = options_.sample_rate.value_or(start->audio_out_sample_rate);
    buffer_size_1s_ = static_cast<size_t>(sample_rate_) * 2;
    if (options_.auto_start_recording) co_await start_recording();
  }

  if (is<AudioBufferStartRecordingFrame>(frame)) {
    co_await start_recording();
  } else if (is<AudioBufferStopRecordingFrame>(frame)) {
    co_await stop_recording();
  }

  if (recording_) co_await process_recording(frame);

  if (is_any<CancelFrame, EndFrame>(frame)) co_await stop_recording();

  co_await push_frame(frame, direction);
}

Awaitable<void> AudioBufferProcessor::process_recording(const FramePtr& frame) {
  // Speaking state is tracked here, not only for turn audio, so the silence insertion below does not
  // cut into an utterance whether or not turn audio is on.
  if (is<UserStartedSpeakingFrame>(frame)) {
    user_speaking_ = true;
  } else if (is<UserStoppedSpeakingFrame>(frame)) {
    user_speaking_ = false;
  } else if (is<BotStartedSpeakingFrame>(frame)) {
    bot_speaking_ = true;
    // No bot audio arrives between replies, so each reply starts the resampler clean.
    output_resampler_.reset();
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    bot_speaking_ = false;
  } else if (is<UserMuteStoppedFrame>(frame)) {
    // Likewise for user audio, which does not arrive while the user is muted.
    input_resampler_.reset();
  }

  std::string resampled;
  if (auto* audio = frame_cast<AudioRawFrame>(frame); audio && is<InputAudioRawFrame>(frame)) {
    resampled = input_resampler_.resample(audio->audio, audio->sample_rate, sample_rate_);
    if (!resampled.empty()) {
      double now = monotonic_secs();
      // Silence for any wall-clock gap since this track was last written (a muted microphone).
      fill_silence_gap(user_audio_, last_user_update_, now, resampled.size());
      last_user_update_ = now;
      // Bring the bot track up to the user's position first, so both tracks start the new audio at the
      // same instant. Not while the bot is speaking: silence in the middle of its utterance crackles.
      if (!bot_speaking_) {
        pad_to(bot_audio_, user_audio_.size());
        // The bot's clock moves up too, so when its audio resumes only the time after this frame is
        // filled, not what the sync above already covered.
        last_bot_update_ = monotonic_secs();
      }
      user_audio_ += resampled;
    }
  } else if (auto* out = frame_cast<AudioRawFrame>(frame); out && is<OutputAudioRawFrame>(frame)) {
    resampled = output_resampler_.resample(out->audio, out->sample_rate, sample_rate_);
    if (!resampled.empty()) {
      double now = monotonic_secs();
      fill_silence_gap(bot_audio_, last_bot_update_, now, resampled.size());
      last_bot_update_ = now;
      if (!user_speaking_) {
        pad_to(user_audio_, bot_audio_.size());
        last_user_update_ = monotonic_secs();
      }
      bot_audio_ += resampled;
    }
  }

  if (options_.buffer_size > 0 &&
      (user_audio_.size() >= options_.buffer_size || bot_audio_.size() >= options_.buffer_size)) {
    co_await emit_audio_data();
    reset_primary_buffers();
  }

  if (options_.enable_turn_audio) co_await process_turn_recording(frame, resampled);
}

Awaitable<void> AudioBufferProcessor::process_turn_recording(const FramePtr& frame, const std::string& resampled) {
  if (is<UserStoppedSpeakingFrame>(frame)) {
    std::string turn = std::exchange(user_turn_audio_, {});
    co_await call_event_handler("on_user_turn_audio_data", turn, sample_rate_, 1);
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    std::string turn = std::exchange(bot_turn_audio_, {});
    co_await call_event_handler("on_bot_turn_audio_data", turn, sample_rate_, 1);
  }

  if (is<InputAudioRawFrame>(frame) && !resampled.empty()) {
    user_turn_audio_ += resampled;
    // VAD tells us the user started speaking late, so while not speaking keep only the last second.
    if (!user_speaking_ && user_turn_audio_.size() > buffer_size_1s_)
      user_turn_audio_.erase(0, user_turn_audio_.size() - buffer_size_1s_);
  } else if (bot_speaking_ && is<OutputAudioRawFrame>(frame) && !resampled.empty()) {
    bot_turn_audio_ += resampled;
  }
}

Awaitable<void> AudioBufferProcessor::emit_audio_data() {
  if (!recording_) co_return;
  if (user_audio_.empty() && bot_audio_.empty()) co_return;
  align_tracks();
  std::string merged = merge_audio_buffers();
  co_await call_event_handler("on_audio_data", merged, sample_rate_, options_.num_channels);
  std::string user = user_audio_;
  std::string bot = bot_audio_;
  co_await call_event_handler("on_track_audio_data", user, bot, sample_rate_, options_.num_channels);
}

void AudioBufferProcessor::fill_silence_gap(std::string& buffer, std::optional<double> last_update, double now,
                                            size_t frame_bytes) {
  if (!last_update || sample_rate_ == 0) return;
  double elapsed = now - *last_update;
  double frame_duration = static_cast<double>(frame_bytes) / (sample_rate_ * 2.0);
  double gap = elapsed - frame_duration;
  if (gap > SILENCE_GAP_THRESHOLD_SECS) {
    auto silence_bytes = static_cast<size_t>(gap * sample_rate_ * 2);
    silence_bytes -= silence_bytes % 2;  // keep 16-bit alignment
    if (silence_bytes > 0) buffer.append(silence_bytes, '\0');
  }
}

void AudioBufferProcessor::align_tracks() {
  size_t target = std::max(user_audio_.size(), bot_audio_.size());
  pad_to(user_audio_, target);
  pad_to(bot_audio_, target);
}

void AudioBufferProcessor::reset_recording() {
  reset_primary_buffers();
  user_turn_audio_.clear();
  bot_turn_audio_.clear();
  last_user_update_.reset();
  last_bot_update_.reset();
}

void AudioBufferProcessor::reset_primary_buffers() {
  user_audio_.clear();
  bot_audio_.clear();
  double now = monotonic_secs();
  last_user_update_ = now;
  last_bot_update_ = now;
}

}  // namespace pipecat
