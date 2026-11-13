#include "pipecat/transports/base_output.hpp"

#include <cmath>
#include <cstring>

#include "pipecat/audio/utils.hpp"
#include "pipecat/utils/image.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
constexpr double BOT_SPEAKING_FRAME_PERIOD = 0.2;

std::string scale_audio(std::string_view pcm, double volume) {
  std::string out(pcm);
  for (size_t i = 0; i + 1 < out.size(); i += 2) {
    int16_t s;
    std::memcpy(&s, out.data() + i, 2);
    auto v = static_cast<int16_t>(std::clamp(s * volume, -32768.0, 32767.0));
    std::memcpy(out.data() + i, &v, 2);
  }
  return out;
}
}  // namespace

void BaseOutputTransport::AudioQueue::put(FramePtr f) {
  items_.push_back(std::move(f));
  cond_.notify_one();
}

Awaitable<FramePtr> BaseOutputTransport::AudioQueue::get() {
  while (items_.empty()) co_await cond_.wait();
  auto f = std::move(items_.front());
  items_.pop_front();
  co_return f;
}

void BaseOutputTransport::AudioQueue::reset() {
  std::erase_if(items_, [](const FramePtr& f) { return f->interruptible; });
}

bool BaseOutputTransport::AudioQueue::has_audio() const {
  for (auto& f : items_)
    if (is<OutputAudioRawFrame>(f)) return true;
  return false;
}

BaseOutputTransport::BaseOutputTransport(TransportParams params, Options options, const char* type_name)
    : FrameProcessor(std::move(options), type_name),
      params_(std::move(params)),
      resampler_(std::make_unique<StreamResampler>()) {}

Awaitable<void> BaseOutputTransport::setup(const FrameProcessorSetup& setup) {
  co_await FrameProcessor::setup(setup);
  sample_rate_ = params_.audio_out_sample_rate.value_or(setup.audio_out_sample_rate);
  audio_chunk_size_ = sample_rate_ / 100 * 2 * params_.audio_out_channels * params_.audio_out_10ms_chunks;
  if (params_.audio_out_filter) co_await params_.audio_out_filter->start(sample_rate_);
}

Awaitable<void> BaseOutputTransport::cleanup() {
  co_await FrameProcessor::cleanup();
  co_await cancel_tasks();
  if (params_.audio_out_filter) co_await params_.audio_out_filter->stop();
}

Awaitable<void> BaseOutputTransport::start(std::shared_ptr<StartFrame>) { co_return; }

Awaitable<void> BaseOutputTransport::set_transport_ready(std::shared_ptr<StartFrame>) {
  create_tasks();
  co_return;
}

Awaitable<void> BaseOutputTransport::stop(std::shared_ptr<EndFrame> frame) {
  // Let queued audio play out, then the end silence.
  if (audio_task_) {
    co_await enqueue_flushed_audio_buffer();
    audio_queue_.put(frame);
    co_await wait_task(audio_task_);
    audio_task_ = nullptr;
  }
  if (clock_task_) co_await cancel_task(std::exchange(clock_task_, nullptr));
}

Awaitable<void> BaseOutputTransport::cancel(std::shared_ptr<CancelFrame>) { co_await cancel_tasks(); }

void BaseOutputTransport::create_tasks() {
  if (!audio_task_) audio_task_ = create_task(audio_task_handler(), "audio_out");
  if (!clock_task_) clock_task_ = create_task(clock_task_handler(), "clock");
}

Awaitable<void> BaseOutputTransport::cancel_tasks() {
  if (audio_task_) co_await cancel_task(std::exchange(audio_task_, nullptr));
  if (clock_task_) co_await cancel_task(std::exchange(clock_task_, nullptr));
}

Awaitable<void> BaseOutputTransport::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  if (auto s = frame_ptr_cast<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await start(s);
  } else if (auto e = frame_ptr_cast<EndFrame>(frame)) {
    co_await stop(e);
    co_await push_frame(frame, direction);
  } else if (auto c = frame_ptr_cast<CancelFrame>(frame)) {
    co_await cancel(c);
    co_await push_frame(frame, direction);
  } else if (is<InterruptionFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await handle_interruptions();
  } else if (is<OutputTransportMessageUrgentFrame>(frame)) {
    co_await send_message(frame);
  } else if (is<OutputDTMFUrgentFrame>(frame)) {
    co_await write_dtmf(frame);
  } else if (is<SystemFrame>(frame) || direction == FrameDirection::Upstream) {
    co_await push_frame(frame, direction);
  } else {
    co_await handle_frame(frame);
  }
}

Awaitable<void> BaseOutputTransport::handle_frame(FramePtr frame) {
  if (auto audio = frame_ptr_cast<OutputAudioRawFrame>(frame)) {
    co_await handle_audio_frame(audio);
  } else if (auto image = frame_ptr_cast<OutputImageRawFrame>(frame); image && !image->sync_with_audio) {
    if (params_.video_out_enabled) {
      auto fitted = co_await fit_output_image(image, {params_.video_out_width, params_.video_out_height});
      co_await write_video_frame(fitted);
    }
    co_await push_frame(frame);
  } else if (is<TTSStoppedFrame>(frame)) {
    // Play the partial chunk left in the buffer before the stop.
    co_await enqueue_flushed_audio_buffer();
    audio_queue_.put(frame);
  } else if (frame->pts) {
    clock_queue_.emplace(*frame->pts, frame);
    clock_cond_.notify_all();
  } else {
    audio_queue_.put(frame);
  }
}

Awaitable<void> BaseOutputTransport::handle_interruptions() {
  audio_queue_.reset();
  std::erase_if(audio_runs_, [](auto& r) { return !r.second; });
  buffered_bytes_ = 0;
  for (auto& r : audio_runs_) buffered_bytes_ += r.first.size();
  std::erase_if(clock_queue_, [](auto& kv) { return kv.second->interruptible; });
  if (audio_runs_.empty() && !audio_queue_.has_audio()) co_await bot_stopped_speaking();
}

void BaseOutputTransport::buffer_audio(std::string_view audio, bool uninterruptible) {
  if (audio.empty()) return;
  if (!audio_runs_.empty() && audio_runs_.back().second == uninterruptible) {
    audio_runs_.back().first.append(audio);
  } else {
    audio_runs_.emplace_back(std::string(audio), uninterruptible);
  }
  buffered_bytes_ += audio.size();
}

std::pair<std::string, bool> BaseOutputTransport::take_audio_chunk() {
  std::string chunk;
  bool uninterruptible = false;
  while (chunk.size() < static_cast<size_t>(audio_chunk_size_) && !audio_runs_.empty()) {
    auto& [audio, run_uninterruptible] = audio_runs_.front();
    uninterruptible = uninterruptible || run_uninterruptible;
    size_t needed = audio_chunk_size_ - chunk.size();
    if (audio.size() <= needed) {
      chunk += audio;
      audio_runs_.pop_front();
    } else {
      chunk.append(audio, 0, needed);
      audio.erase(0, needed);
    }
  }
  buffered_bytes_ -= chunk.size();
  return {chunk, uninterruptible};
}

void BaseOutputTransport::enqueue_audio_chunk(std::string audio, bool uninterruptible) {
  FramePtr chunk;
  if (last_audio_is_tts_) {
    chunk = std::make_shared<TTSAudioRawFrame>(std::move(audio), sample_rate_, params_.audio_out_channels);
  } else {
    chunk = std::make_shared<OutputAudioRawFrame>(std::move(audio), sample_rate_, params_.audio_out_channels);
  }
  chunk->interruptible = !uninterruptible;
  audio_queue_.put(chunk);
}

Awaitable<void> BaseOutputTransport::handle_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  if (!params_.audio_out_enabled) co_return;
  auto resampled = resampler_->resample(frame->audio, frame->sample_rate, sample_rate_);
  last_audio_is_tts_ = is<TTSAudioRawFrame>(frame);
  buffer_audio(resampled, !frame->interruptible);
  while (buffered_bytes_ >= static_cast<size_t>(audio_chunk_size_) && audio_chunk_size_ > 0) {
    auto [audio, uninterruptible] = take_audio_chunk();
    enqueue_audio_chunk(std::move(audio), uninterruptible);
  }
}

Awaitable<void> BaseOutputTransport::enqueue_flushed_audio_buffer() {
  bool last_uninterruptible = !audio_runs_.empty() && audio_runs_.back().second;
  buffer_audio(resampler_->flush(), last_uninterruptible);
  while (buffered_bytes_ >= static_cast<size_t>(audio_chunk_size_) && audio_chunk_size_ > 0) {
    auto [audio, u] = take_audio_chunk();
    enqueue_audio_chunk(std::move(audio), u);
  }
  if (!audio_runs_.empty()) {
    auto [audio, u] = take_audio_chunk();
    audio.resize(audio_chunk_size_, '\0');
    enqueue_audio_chunk(std::move(audio), u);
  }
  co_return;
}

Awaitable<void> BaseOutputTransport::bot_started_speaking() {
  if (bot_speaking_) co_return;
  bot_speaking_ = true;
  logger::debug("Bot started speaking");
  co_await broadcast_frame<BotStartedSpeakingFrame>();
}

Awaitable<void> BaseOutputTransport::bot_stopped_speaking() {
  if (!bot_speaking_) co_return;
  bot_speaking_ = false;
  tts_audio_received_ = false;
  audio_runs_.clear();
  buffered_bytes_ = 0;
  resampler_->reset();
  logger::debug("Bot stopped speaking");
  co_await broadcast_frame<BotStoppedSpeakingFrame>();
}

Awaitable<void> BaseOutputTransport::bot_currently_speaking() {
  co_await bot_started_speaking();
  double now = unix_time();
  if (now - bot_speaking_frame_time_ >= BOT_SPEAKING_FRAME_PERIOD) {
    co_await broadcast_frame<BotSpeakingFrame>();
    bot_speaking_frame_time_ = now;
  }
  bot_speech_last_time_ = now;
}

Awaitable<void> BaseOutputTransport::handle_queued_frame(FramePtr frame) {
  if (is<TTSAudioRawFrame>(frame)) {
    tts_audio_received_ = true;
    co_await bot_currently_speaking();
  } else if (auto* a = frame_cast<SpeechOutputAudioRawFrame>(frame)) {
    if (!is_silence(a->audio)) {
      co_await bot_currently_speaking();
    } else if (unix_time() - bot_speech_last_time_ > BOT_VAD_STOP_SECS) {
      co_await bot_stopped_speaking();
    }
  } else if (is<OutputAudioRawFrame>(frame)) {
    // Plain audio (e.g. sounds) doesn't count as speech.
  } else if (auto image = frame_ptr_cast<OutputImageRawFrame>(frame)) {
    auto fitted = co_await fit_output_image(image, {params_.video_out_width, params_.video_out_height});
    co_await write_video_frame(fitted);
  } else if (is<OutputTransportMessageFrame>(frame)) {
    co_await send_message(frame);
  } else if (is<OutputDTMFFrame>(frame)) {
    co_await write_dtmf(frame);
  } else if (is<TTSStoppedFrame>(frame)) {
    if (tts_audio_received_) {
      logger::debug("Bot stopped speaking based on TTSStoppedFrame");
      co_await bot_stopped_speaking();
    }
  } else if (is<FilterControlFrame>(frame) && params_.audio_out_filter) {
    co_await params_.audio_out_filter->process_frame(frame);
  } else if (auto* v = frame_cast<VolumeFrame>(frame)) {
    params_.audio_out_volume = v->volume;
  } else if (auto* g = frame_cast<VolumeGainFrame>(frame)) {
    volume_gain_ = g->gain;
  } else {
    co_await write_transport_frame(frame);
  }
}

Awaitable<bool> BaseOutputTransport::internal_write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  if (!is_usable()) co_return false;
  bool timed_out = false;
  bool ok = false;
  try {
    ok = co_await wait_for(write_audio_frame(frame), Seconds(params_.audio_out_write_timeout_secs));
  } catch (const TimeoutError&) {
    timed_out = true;
  }
  if (timed_out) {
    co_await push_error(name() + " timed out writing audio to the transport; the peer has stopped reading", nullptr,
                        false, std::nullopt, true);
    co_return false;
  }
  co_return ok;
}

Awaitable<void> BaseOutputTransport::audio_task_handler() {
  while (true) {
    FramePtr frame;
    bool timed_out = false;
    try {
      frame = co_await wait_for(audio_queue_.get(), Seconds(BOT_VAD_STOP_FALLBACK_SECS));
    } catch (const TimeoutError&) {
      timed_out = true;
    }
    if (timed_out) {
      co_await bot_stopped_speaking();
      continue;
    }

    if (is<EndFrame>(frame)) {
      if (params_.audio_out_end_silence_secs > 0 && params_.audio_out_enabled) {
        auto silence = std::make_shared<OutputAudioRawFrame>(
            std::string(static_cast<size_t>(sample_rate_) * 2 * params_.audio_out_end_silence_secs, '\0'), sample_rate_,
            1);
        co_await internal_write_audio_frame(silence);
      }
      break;
    }

    auto audio = frame_ptr_cast<OutputAudioRawFrame>(frame);
    if (audio && audio->audio.empty()) continue;
    if (audio) {
      if (params_.audio_out_filter) audio->audio = co_await params_.audio_out_filter->filter(std::move(audio->audio));
      double volume = params_.audio_out_volume * volume_gain_;
      if (volume != 1.0) audio->audio = scale_audio(audio->audio, volume);
    }

    co_await handle_queued_frame(frame);

    bool push_downstream = true;
    if (audio) {
      std::exception_ptr error;
      try {
        push_downstream = co_await internal_write_audio_frame(audio);
      } catch (...) {
        error = std::current_exception();
      }
      if (error) {
        if (is_cancellation(error)) std::rethrow_exception(error);
        logger::error("{} Error writing {} to transport: {}", name(), frame->name(), exception_message(error));
        push_downstream = false;
      }
    }
    if (push_downstream) co_await push_frame(frame);
  }
}

Awaitable<void> BaseOutputTransport::clock_task_handler() {
  while (true) {
    while (clock_queue_.empty()) co_await clock_cond_.wait();
    auto it = clock_queue_.begin();
    int64_t wait_ns = it->first - get_clock().get_time();
    if (wait_ns > 0) {
      try {
        co_await wait_for(clock_cond_.wait(), Seconds(wait_ns / 1e9));
        continue;  // Something new arrived; recheck the earliest.
      } catch (const TimeoutError&) {
      }
    }
    if (clock_queue_.empty()) continue;
    it = clock_queue_.begin();
    auto frame = it->second;
    clock_queue_.erase(it);
    co_await handle_queued_frame(frame);
    co_await push_frame(frame);
  }
}

}  // namespace pipecat
