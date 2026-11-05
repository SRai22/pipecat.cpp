// The output side of a transport.
#pragma once

#include <deque>
#include <map>

#include "pipecat/transports/base_transport.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Silence after which the bot is considered to have stopped speaking.
inline constexpr double BOT_VAD_STOP_SECS = 0.35;
/// With no audio at all for this long, the bot has stopped speaking.
inline constexpr double BOT_VAD_STOP_FALLBACK_SECS = 3.0;

/// Plays audio, shows images and sends messages through the transport.
///
/// Audio is resampled to the transport's rate and cut into chunks of
/// `audio_out_10ms_chunks` x 10ms. Chunks and the frames between them
/// (e.g. TTSTextFrames) go through one queue, so text leaves the transport
/// when the audio before it has been played. The transport reports
/// BotStartedSpeakingFrame / BotStoppedSpeakingFrame / BotSpeakingFrame
/// from the audio it plays. Interruptions drop queued audio.
///
/// Subclasses implement `write_audio_frame()` (which should take about as
/// long as the audio lasts, pacing playback), and optionally
/// `write_video_frame()`, `send_message()` and `write_dtmf()`.
class BaseOutputTransport : public FrameProcessor {
 public:
  BaseOutputTransport(TransportParams params, Options options, const char* type_name);

  int sample_rate() const { return sample_rate_; }
  int audio_chunk_size() const { return audio_chunk_size_; }
  const TransportParams& params() const { return params_; }

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;

  virtual Awaitable<void> start(std::shared_ptr<StartFrame> frame);
  virtual Awaitable<void> stop(std::shared_ptr<EndFrame> frame);
  virtual Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame);
  /// Starts the media tasks; call once the transport can send.
  virtual Awaitable<void> set_transport_ready(std::shared_ptr<StartFrame> frame);

  /// Writes audio to the transport. Returns false if it wasn't taken.
  virtual Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) { co_return true; }
  virtual Awaitable<bool> write_video_frame(std::shared_ptr<OutputImageRawFrame> frame) { co_return true; }
  virtual Awaitable<void> send_message(FramePtr frame) { co_return; }
  virtual Awaitable<void> write_dtmf(FramePtr frame) { co_return; }
  /// Called for other frames reaching the transport in order (e.g. to serialize them).
  virtual Awaitable<void> write_transport_frame(FramePtr frame) { co_return; }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 protected:
  TransportParams params_;
  int sample_rate_ = 0;
  int audio_chunk_size_ = 0;

 private:
  /// Audio chunks and the frames synchronized with them.
  class AudioQueue {
   public:
    void put(FramePtr f);
    Awaitable<FramePtr> get();
    void reset();  ///< Drops interruptible frames.
    bool has_audio() const;
    bool empty() const { return items_.empty(); }

   private:
    std::deque<FramePtr> items_;
    Condition cond_;
  };

  Awaitable<void> handle_frame(FramePtr frame);
  Awaitable<void> handle_interruptions();
  Awaitable<void> handle_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame);
  Awaitable<void> enqueue_flushed_audio_buffer();
  void buffer_audio(std::string_view audio, bool uninterruptible);
  std::pair<std::string, bool> take_audio_chunk();
  void enqueue_audio_chunk(std::string audio, bool uninterruptible);
  Awaitable<void> bot_started_speaking();
  Awaitable<void> bot_stopped_speaking();
  Awaitable<void> bot_currently_speaking();
  Awaitable<void> handle_queued_frame(FramePtr frame);
  Awaitable<bool> internal_write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame);
  Awaitable<void> audio_task_handler();
  Awaitable<void> clock_task_handler();
  void create_tasks();
  Awaitable<void> cancel_tasks();

  std::unique_ptr<BaseAudioResampler> resampler_;
  std::deque<std::pair<std::string, bool>> audio_runs_;
  size_t buffered_bytes_ = 0;
  bool last_audio_is_tts_ = false;
  AudioQueue audio_queue_;
  std::multimap<int64_t, FramePtr> clock_queue_;
  Condition clock_cond_;
  Task audio_task_;
  Task clock_task_;
  bool bot_speaking_ = false;
  bool tts_audio_received_ = false;
  double bot_speaking_frame_time_ = 0;
  double bot_speech_last_time_ = 0;
  double volume_gain_ = 1.0;
};

}  // namespace pipecat
