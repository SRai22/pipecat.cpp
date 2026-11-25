// A buffer that keeps one stretch of speech, with the audio just before it.
#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Keeps the audio of one stretch of speech, with the audio just before it. Between stretches it keeps only
/// the last `pre_speech_secs`, which holds the start of speech the VAD reports late. From `start()` to
/// `stop()` it keeps everything, or the last `max_secs` of it; `stop()` returns the segment. 16-bit mono PCM.
class SpeechSegmentBuffer {
 public:
  explicit SpeechSegmentBuffer(double pre_speech_secs = 1.0, std::optional<double> max_secs = std::nullopt)
      : pre_speech_secs_(pre_speech_secs), max_secs_(max_secs) {}

  void set_sample_rate(int sample_rate) {
    sample_rate_ = sample_rate;
    trim();
  }
  /// The most seconds a segment keeps (its last ones), or nullopt to keep it all.
  void set_max_secs(std::optional<double> max_secs) {
    max_secs_ = max_secs;
    trim();
  }

  void append(std::string_view audio) {
    buffer_.append(audio);
    trim();
  }
  /// Starts a segment, with the audio kept from before it.
  void start() { speaking_ = true; }
  /// Ends the segment and returns its audio, emptying the buffer.
  std::string stop() {
    speaking_ = false;
    return std::exchange(buffer_, {});
  }
  void clear() { buffer_.clear(); }
  size_t size() const { return buffer_.size(); }

 private:
  void trim() {
    auto limit = speaking_ ? (max_secs_ ? std::optional<size_t>(bytes(*max_secs_)) : std::nullopt)
                           : std::optional<size_t>(bytes(pre_speech_secs_));
    if (limit && buffer_.size() > *limit) buffer_.erase(0, buffer_.size() - *limit);
  }
  size_t bytes(double secs) const { return static_cast<size_t>(sample_rate_ * secs) * 2; }

  double pre_speech_secs_;
  std::optional<double> max_secs_;
  int sample_rate_ = 0;
  std::string buffer_;
  bool speaking_ = false;
};

}  // namespace pipecat
