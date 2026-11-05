#include "pipecat/audio/vad/vad_analyzer.hpp"

#include <cmath>
#include <cstring>

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

VADAnalyzer::VADAnalyzer(std::optional<int> sample_rate, VADParams params)
    : init_sample_rate_(sample_rate), params_(params) {}

void VADAnalyzer::set_sample_rate(int sample_rate) {
  sample_rate_ = init_sample_rate_.value_or(sample_rate);
  set_params(params_);
}

void VADAnalyzer::set_params(const VADParams& params) {
  logger::debug("Setting VAD params to: confidence={} start_secs={} stop_secs={} min_volume={}", params.confidence,
                params.start_secs, params.stop_secs, params.min_volume);
  params_ = params;
  if (sample_rate_ <= 0) return;
  int frames = num_frames_required();
  vad_frames_num_bytes_ = frames * num_channels() * 2;
  double secs_per_window = static_cast<double>(frames) / sample_rate_;
  vad_start_frames_ = static_cast<int>(std::lround(params_.start_secs / secs_per_window));
  vad_stop_frames_ = static_cast<int>(std::lround(params_.stop_secs / secs_per_window));
  vad_starting_count_ = 0;
  vad_stopping_count_ = 0;
  vad_state_ = VADState::Quiet;
}

VADState VADAnalyzer::analyze_audio(std::string_view buffer) {
  vad_buffer_.append(buffer);
  if (vad_frames_num_bytes_ <= 0 || static_cast<int>(vad_buffer_.size()) < vad_frames_num_bytes_) return vad_state_;

  size_t offset = 0;
  while (vad_buffer_.size() - offset >= static_cast<size_t>(vad_frames_num_bytes_)) {
    std::string_view window(vad_buffer_.data() + offset, vad_frames_num_bytes_);
    offset += vad_frames_num_bytes_;

    float confidence = voice_confidence(window);
    volume_tracker_.update(window, sample_rate_);
    double volume = exp_smoothing(volume_tracker_.volume(), prev_volume_, 0.2);
    prev_volume_ = volume;

    bool speaking = confidence >= params_.confidence && volume >= params_.min_volume;
    if (speaking) {
      switch (vad_state_) {
        case VADState::Quiet:
          vad_state_ = VADState::Starting;
          vad_starting_count_ = 1;
          break;
        case VADState::Starting: ++vad_starting_count_; break;
        case VADState::Stopping:
          vad_state_ = VADState::Speaking;
          vad_stopping_count_ = 0;
          break;
        default: break;
      }
    } else {
      switch (vad_state_) {
        case VADState::Starting:
          vad_state_ = VADState::Quiet;
          vad_starting_count_ = 0;
          break;
        case VADState::Speaking:
          vad_state_ = VADState::Stopping;
          vad_stopping_count_ = 1;
          break;
        case VADState::Stopping: ++vad_stopping_count_; break;
        default: break;
      }
    }
  }
  vad_buffer_.erase(0, offset);

  if (vad_state_ == VADState::Starting && vad_starting_count_ >= vad_start_frames_) {
    vad_state_ = VADState::Speaking;
    vad_starting_count_ = 0;
  }
  if (vad_state_ == VADState::Stopping && vad_stopping_count_ >= vad_stop_frames_) {
    vad_state_ = VADState::Quiet;
    vad_stopping_count_ = 0;
  }
  return vad_state_;
}

EnergyVADAnalyzer::EnergyVADAnalyzer(std::optional<int> sample_rate, VADParams params, float rms_threshold)
    : VADAnalyzer(sample_rate, params), rms_threshold_(rms_threshold) {}

int EnergyVADAnalyzer::num_frames_required() const { return sample_rate_ == 8000 ? 256 : 512; }

float EnergyVADAnalyzer::voice_confidence(std::string_view buffer) {
  double sum = 0;
  size_t n = buffer.size() / 2;
  for (size_t i = 0; i < n; ++i) {
    int16_t s;
    std::memcpy(&s, buffer.data() + 2 * i, 2);
    double v = s / 32768.0;
    sum += v * v;
  }
  return n && std::sqrt(sum / n) >= rms_threshold_ ? 1.0f : 0.0f;
}

}  // namespace pipecat
