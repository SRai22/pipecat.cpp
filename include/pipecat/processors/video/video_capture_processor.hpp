// A video source (webcam, file, stream, image sequence) as a pipeline processor. Needs pipecat built with
// PIPECAT_WITH_OPENCV.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/video_in_sampler.hpp"
#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct VideoCaptureOptions {
  /// A camera index, or a file path, stream URL or image-sequence pattern (`frames/img_%03d.png`).
  std::variant<int, std::string> source = 0;
  /// Which frames to pass on, as `VideoInSampler`: `nullopt` every frame, `0` only frames that answer an
  /// image request (what a vision function call needs), `N` frames per second.
  std::optional<int> framerate = 0;
  /// Set on every frame, and the user an image request must name (or leave empty) to be answered here.
  std::string user_id = "user";
  /// Set as the frames' `transport_source`, and the `video_source` a request must name (or leave empty).
  std::string video_source = "camera";
  std::optional<std::string> name;
  /// Start a file or image sequence again when it ends, for a demo that should not stop. Ignored for a camera or a
  /// stream; a source that yields no frame after a restart still ends.
  bool loop = false;
};

/// Reads frames with `cv::VideoCapture` on a worker thread from the `StartFrame` on and pushes them
/// downstream as `UserImageRawFrame`s (`BGR`, OpenCV's own order), sampled by `framerate`. It stands where
/// an input transport's camera would: a `UserImageRequestFrame` for its user and source is answered with
/// the next frame, which carries the request, so a vision function call completes the same way with any
/// source. A request it cannot answer (no capture, or the source ended) is completed with an error
/// result. Files are read at their own frame rate; a source that ends just stops producing frames.
///
/// Place it where an input transport would be, ahead of the aggregators. The frame is not forwarded
/// when it is a request for this source.
class VideoCaptureProcessor : public FrameProcessor {
 public:
  explicit VideoCaptureProcessor(VideoCaptureOptions options = {});

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> cleanup() override;

  /// Changes the sampling framerate; takes effect on the next frame.
  void set_framerate(std::optional<int> framerate) { sampler_.set_framerate(framerate); }

 private:
  struct Capture;
  Awaitable<void> open_capture();
  Awaitable<void> stop_capture();
  Awaitable<void> read_loop(std::shared_ptr<Capture> capture);
  Awaitable<void> answer_requests(std::vector<std::shared_ptr<UserImageRequestFrame>> requests,
                                  const std::string& error);
  bool addressed_to_us(const UserImageRequestFrame& request) const;

  VideoCaptureOptions options_;
  VideoInSampler sampler_;
  std::shared_ptr<Capture> capture_;
  Task read_task_;
};

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
