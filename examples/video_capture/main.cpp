// Lists the cameras OpenCV can open, lets you pick one, and shows it at 15 fps in a window through a
// VideoCaptureProcessor. Press q or Esc, or close the window, to stop. No network or API keys needed.
//
//   example_video_capture            pick a camera from the list
//   example_video_capture 1          camera index 1
//   example_video_capture clip.mp4   a video file

#include <opencv2/highgui.hpp>
#include <opencv2/videoio.hpp>

#include <chrono>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/video/video_capture_processor.hpp"
#include "pipecat/utils/image_cv.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

constexpr int kFramerate = 15;
constexpr int kMaxCameras = 8;

struct Camera {
  int index;
  int width;
  int height;
};

/// Opens each index in turn; one that opens and yields a frame is a camera.
std::vector<Camera> discover_cameras() {
  std::vector<Camera> cameras;
  for (int i = 0; i < kMaxCameras; ++i) {
    cv::VideoCapture cap(i);
    cv::Mat frame;
    if (cap.isOpened() && cap.read(frame)) cameras.push_back({i, frame.cols, frame.rows});
  }
  return cameras;
}

/// Shows each image in a window and measures the rate; asks to stop on q, Esc or a closed window.
class WindowProcessor : public FrameProcessor {
 public:
  explicit WindowProcessor(std::function<Awaitable<void>()> on_quit)
      : FrameProcessor({}, "WindowProcessor"), on_quit_(std::move(on_quit)) {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* image = frame_cast<UserImageRawFrame>(frame); image && !quit_) {
      // Runs on the pipeline's thread every time, which is the thread HighGUI wants.
      cv::imshow(kWindow, image_view(*image));
      int key = cv::waitKey(1);
      bool closed = cv::getWindowProperty(kWindow, cv::WND_PROP_VISIBLE) < 1;
      if (key == 'q' || key == 27 || closed) {
        quit_ = true;
        co_await on_quit_();
      }
      report_rate();
    } else if (is<EndFrame>(frame) || is<CancelFrame>(frame)) {
      cv::destroyAllWindows();
    }
    co_await push_frame(frame, direction);
  }

 private:
  static constexpr const char* kWindow = "pipecat video_capture (q to quit)";

  void report_rate() {
    using clock = std::chrono::steady_clock;
    ++shown_;
    auto now = clock::now();
    if (window_start_ == clock::time_point{}) window_start_ = now;
    double secs = std::chrono::duration<double>(now - window_start_).count();
    if (secs >= 2.0) {
      std::cout << shown_ / secs << " fps\n";
      shown_ = 0;
      window_start_ = now;
    }
  }

  std::function<Awaitable<void>()> on_quit_;
  bool quit_ = false;
  int shown_ = 0;
  std::chrono::steady_clock::time_point window_start_{};
};

std::variant<int, std::string> choose_source(int argc, char** argv) {
  if (argc > 1) {
    std::string arg = argv[1];
    if (arg.find_first_not_of("0123456789") == std::string::npos) return std::stoi(arg);
    return arg;
  }
  auto cameras = discover_cameras();
  if (cameras.empty()) {
    std::cerr << "No camera found.\n";
    std::exit(1);
  }
  std::cout << "Cameras:\n";
  for (auto& c : cameras) std::cout << "  " << c.index << ": " << c.width << "x" << c.height << "\n";
  std::cout << "Select a camera [" << cameras.front().index << "]: " << std::flush;
  std::string line;
  std::getline(std::cin, line);
  if (line.empty()) return cameras.front().index;
  try {
    return std::stoi(line);
  } catch (const std::exception&) {
    std::cerr << "Not a camera index: " << line << "\n";
    std::exit(1);
  }
}

}  // namespace

int main(int argc, char** argv) {
  VideoCaptureOptions options;
  options.source = choose_source(argc, argv);
  options.framerate = kFramerate;

  run_main([options]() -> Awaitable<void> {
    std::shared_ptr<PipelineWorker> worker;
    auto window = std::make_shared<WindowProcessor>(
        [&worker]() -> Awaitable<void> { co_await worker->queue_frame(std::make_shared<EndFrame>()); });
    auto pipeline = std::make_shared<Pipeline>(
        std::vector<FrameProcessorPtr>{std::make_shared<VideoCaptureProcessor>(options), window});
    worker = std::make_shared<PipelineWorker>(pipeline);
    WorkerRunner runner(co_await asio::this_coro::executor);
    co_await runner.add_worker(worker);
    co_await runner.run();
  });
  return 0;
}
