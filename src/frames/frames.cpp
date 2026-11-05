#include "pipecat/frames/frames.hpp"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <unordered_map>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

uint64_t obj_id() {
  static std::atomic<uint64_t> next{0};
  return next++;
}

namespace {

uint64_t next_type_count(const char* type_name) {
  static std::mutex mutex;
  static std::unordered_map<std::string, uint64_t> counts;
  std::lock_guard lock(mutex);
  return counts[type_name]++;
}

}  // namespace

double unix_time() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

Frame::Frame() : id(obj_id()) {}

const std::string& Frame::name() const {
  if (name_.empty()) name_ = std::format("{}#{}", type_name(), next_type_count(type_name()));
  return name_;
}

void Frame::renew_identity() {
  id = obj_id();
  name_.clear();
}

bool matches_any(const FramePtr& f, const std::vector<FrameTypeTest>& types) {
  for (const auto& t : types)
    if (t(f)) return true;
  return false;
}

AudioRawFrame::AudioRawFrame(std::string audio_, int sample_rate_, int num_channels_)
    : audio(std::move(audio_)), sample_rate(sample_rate_), num_channels(num_channels_) {
  num_frames = num_channels > 0 ? static_cast<int>(audio.size() / (num_channels * 2)) : 0;
}

std::string TextFrame::to_string() const {
  return std::format("{}(pts: {}, text: [{}])", name(), pts ? std::to_string(*pts) : "None", text);
}

std::string ErrorFrame::to_string() const {
  return std::format("{}(error: {}, fatal: {})", name(), error, fatal);
}

}  // namespace pipecat
