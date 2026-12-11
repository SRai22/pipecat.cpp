#include "pipecat/processors/video/video_capture_processor.hpp"

#include <opencv2/videoio.hpp>

#include "pipecat/clocks/clocks.hpp"
#include "pipecat/utils/image_cv.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {
double monotonic_secs() { return monotonic_ns() / 1e9; }

std::string describe(const std::variant<int, std::string>& source) {
  return std::holds_alternative<int>(source) ? "camera " + std::to_string(std::get<int>(source))
                                             : std::get<std::string>(source);
}
}  // namespace

/// The OpenCV capture. Shared with the thread blocked in `read()`, which can outlive a cancelled
/// read loop; the device is released when the last holder lets go.
struct VideoCaptureProcessor::Capture {
  cv::VideoCapture cap;
};

VideoCaptureProcessor::VideoCaptureProcessor(VideoCaptureOptions options)
    : FrameProcessor({.name = options.name}, "VideoCaptureProcessor"),
      options_(std::move(options)),
      sampler_(options_.framerate) {}

Awaitable<void> VideoCaptureProcessor::cleanup() {
  co_await stop_capture();
  co_await FrameProcessor::cleanup();
}

bool VideoCaptureProcessor::addressed_to_us(const UserImageRequestFrame& request) const {
  return (request.user_id.empty() || request.user_id == options_.user_id) &&
         request.video_source.value_or(options_.video_source) == options_.video_source;
}

Awaitable<void> VideoCaptureProcessor::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  if (is<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
    co_await open_capture();
  } else if (auto request = frame_ptr_cast<UserImageRequestFrame>(frame); request && addressed_to_us(*request)) {
    if (capture_) {
      sampler_.add_request(request);
    } else {
      std::vector<std::shared_ptr<UserImageRequestFrame>> one{request};  // GCC 13 crashes on {request} here
      co_await answer_requests(std::move(one), "No " + options_.video_source + " video is being captured.");
    }
  } else if (is<EndFrame>(frame) || is<CancelFrame>(frame)) {
    co_await stop_capture();
    co_await push_frame(frame, direction);
  } else {
    co_await push_frame(frame, direction);
  }
}

Awaitable<void> VideoCaptureProcessor::open_capture() {
  if (capture_) co_return;
  auto capture = std::make_shared<Capture>();
  bool opened = false;
  std::exception_ptr failure;
  try {
    opened = co_await to_thread([capture, source = options_.source] {
      if (std::holds_alternative<int>(source)) return capture->cap.open(std::get<int>(source));
      const auto& path = std::get<std::string>(source);
      // A pattern is an image sequence; left to pick, Windows opens its first image as a one-frame video.
      return path.find('%') != std::string::npos ? capture->cap.open(path, cv::CAP_IMAGES) : capture->cap.open(path);
    });
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure || !opened) {
    co_await push_error("Could not open video source " + describe(options_.source), failure);
    co_return;
  }
  capture_ = capture;
  read_task_ = create_task(read_loop(capture), "video_capture");
}

Awaitable<void> VideoCaptureProcessor::stop_capture() {
  if (read_task_) co_await cancel_task(std::exchange(read_task_, nullptr));
  capture_.reset();
  co_await answer_requests(sampler_.take_requests(), "Video capture stopped.");
}

Awaitable<void> VideoCaptureProcessor::answer_requests(std::vector<std::shared_ptr<UserImageRequestFrame>> requests,
                                                       const std::string& error) {
  if (!requests.empty()) logger::warning("{}: {}", name(), error);
  for (auto& request : requests) {
    if (request->result_callback) co_await request->result_callback(json::object{{"error", error}}, std::nullopt);
  }
}

Awaitable<void> VideoCaptureProcessor::read_loop(std::shared_ptr<Capture> capture) {
  // A file or image sequence is read as fast as it decodes, so it is paced to its own frame rate; a
  // camera or a stream (a URL) paces itself. An image sequence has none (OpenCV reports 1): 25 fps.
  bool paced = std::holds_alternative<std::string>(options_.source) &&
               std::get<std::string>(options_.source).find("://") == std::string::npos;
  bool sequence = paced && std::get<std::string>(options_.source).find('%') != std::string::npos;
  double fps = sequence ? 25 : capture->cap.get(cv::CAP_PROP_FPS);
  if (fps <= 0) fps = 25;
  bool read_since_restart = false;
  while (true) {
    cv::Mat mat = co_await to_thread([capture] {
      cv::Mat m;
      if (!capture->cap.read(m)) m.release();
      return m;
    });
    if (mat.empty()) {
      bool restarted = false;
      if (options_.loop && paced && read_since_restart)
        restarted = co_await to_thread([capture] { return capture->cap.set(cv::CAP_PROP_POS_FRAMES, 0); });
      if (!restarted) break;
      read_since_restart = false;
      continue;
    }
    read_since_restart = true;

    auto decision = sampler_.sample(monotonic_secs());
    if (decision.due) {
      std::shared_ptr<UserImageRawFrame> image;
      try {
        image = make_user_image(mat, mat.channels() == 1 ? "L" : mat.channels() == 4 ? "BGRA" : "BGR",
                                options_.user_id);
      } catch (const std::invalid_argument& e) {
        logger::error("{}: unsupported frame from {}: {}", name(), describe(options_.source), e.what());
        break;
      }
      image->transport_source = options_.video_source;
      if (decision.request) {
        image->text = decision.request->text;
        image->append_to_context = decision.request->append_to_context;
        image->request = decision.request;
      }
      co_await push_frame(image);
    }
    if (paced) co_await sleep(Seconds(1.0 / fps));
  }
  logger::info("{}: video source {} ended", name(), describe(options_.source));
  capture_.reset();  // a request from now on is answered with an error, not queued for a frame that never comes
  co_await answer_requests(sampler_.take_requests(), "The video source ended.");
}

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
