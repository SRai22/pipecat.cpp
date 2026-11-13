#include "pipecat/utils/video_in_sampler.hpp"

#include <algorithm>
#include <utility>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
/// How early a frame may arrive and still count as due: jitter in the stream, at most half an interval.
constexpr double JITTER_TOLERANCE_SECS = 0.05;
}  // namespace

std::vector<std::shared_ptr<UserImageRequestFrame>> VideoInSampler::take_requests() {
  return std::exchange(requests_, {});
}

VideoInSampler::Decision VideoInSampler::sample(double now) {
  Decision decision;
  // A waiting request is always answered by this frame.
  if (!requests_.empty()) {
    decision.request = std::move(requests_.front());
    requests_.erase(requests_.begin());
  }

  if (!framerate_) {
    decision.due = true;
    return decision;
  }
  if (*framerate_ <= 0) {
    decision.due = decision.request != nullptr;
    return decision;
  }

  double interval = 1.0 / *framerate_;
  double tolerance = std::min(JITTER_TOLERANCE_SECS, interval / 2);

  if (!decision.request && now < next_time_ - tolerance) return decision;  // too early

  if (decision.request || now - next_time_ > interval) {
    next_time_ = now + interval;  // fresh start: a request, the first frame, or a stall
  } else {
    next_time_ = std::max(next_time_, now - tolerance) + interval;  // on schedule
  }
  decision.due = true;
  return decision;
}

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
