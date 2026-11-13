// Chooses which frames of one incoming video source a capture passes on.
#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "pipecat/frames/frames.hpp"
#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A camera or screen share sends frames at its own rate, often 15-30 a second, while a bot usually wants
/// fewer: a vision bot may want one a second, or a frame only when it asks for one. A capture calls
/// `sample()` for every frame that arrives and passes the frame on or drops it as told.
///
/// The framerate decides which frames are passed on:
///
/// - `nullopt`: every frame.
/// - `0`: only frames that answer an image request.
/// - `N > 0`: `N` frames per second, on a fixed schedule (below).
///
/// Whatever the framerate, an image request queued with `add_request()` is answered by the next frame,
/// which is passed on with the request.
///
/// For `N > 0` a frame is due once its scheduled time comes, or up to a tolerance before it, since frames
/// never arrive exactly on time. The next frame is scheduled one interval after this frame's *scheduled*
/// time, so the rate does not drift; a frame arriving late moves the schedule to its arrival. The first
/// frame, a frame that answers a request, and the first frame after a stall (more than an interval past
/// its scheduled time) start a new schedule from their arrival, so a stall is not followed by a burst.
/// The tolerance is the smaller of 50 ms and half an interval.
///
/// Not thread-safe: call it from one coroutine context.
class VideoInSampler {
 public:
  struct Decision {
    bool due = false;                                 ///< Pass the frame on.
    std::shared_ptr<UserImageRequestFrame> request;   ///< The request the frame answers, if any.
  };

  explicit VideoInSampler(std::optional<int> framerate) : framerate_(framerate) {}

  std::optional<int> framerate() const { return framerate_; }
  void set_framerate(std::optional<int> framerate) { framerate_ = framerate; }

  /// Queues an image request for the next frame to answer.
  void add_request(std::shared_ptr<UserImageRequestFrame> request) { requests_.push_back(std::move(request)); }
  /// Removes and returns the requests waiting for a frame, oldest first.
  std::vector<std::shared_ptr<UserImageRequestFrame>> take_requests();

  /// Decides on the frame that arrived at `now` (seconds on any steady clock).
  Decision sample(double now);

 private:
  std::optional<int> framerate_;
  double next_time_ = 0;  ///< When the next frame is due; zero before the first frame.
  std::vector<std::shared_ptr<UserImageRequestFrame>> requests_;
};

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
