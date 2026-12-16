// What one camera frame costs on its way through a vision bot: times the steps vision_voice_bot takes, on a synthetic
// frame, and the whole path before and after the "encode once" change. No camera, network or API keys needed.
//
//   example_vision_bench [frames]     (default 100 per size; sizes 640x480 and 1920x1080)

#include <algorithm>
#include <chrono>
#include <iostream>
#include <iomanip>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "pipecat/utils/image.hpp"
#include "pipecat/utils/image_cv.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

using Clock = std::chrono::steady_clock;

/// Median milliseconds of `n` runs of `f` (after a warm-up run).
template <class F>
double median_ms(int n, F&& f) {
  f();
  std::vector<double> t;
  for (int i = 0; i < n; ++i) {
    auto a = Clock::now();
    f();
    t.push_back(std::chrono::duration<double, std::milli>(Clock::now() - a).count());
  }
  std::sort(t.begin(), t.end());
  return t[t.size() / 2];
}

/// A frame with some structure and some noise, so JPEG sizes are not unrealistically small.
cv::Mat synthetic_frame(int w, int h) {
  cv::Mat m(h, w, CV_8UC3);
  cv::randu(m, 0, 255);
  cv::GaussianBlur(m, m, {0, 0}, 3);
  for (int i = 0; i < 6; ++i) cv::rectangle(m, {w * i / 7, h / 4, w / 9, h / 2}, {40.0 * i, 200, 255 - 30.0 * i}, -1);
  return m;
}

/// What `render()` in vision_voice_bot did: copy the frame, draw boxes, encode as JPEG.
std::string render_with_boxes(const UserImageRawFrame& image, int boxes) {
  cv::Mat view = image_view(image).clone();
  for (int i = 0; i < boxes; ++i) {
    cv::rectangle(view, {20 + 30 * i, 40, 80, 120}, {200, 100, 50}, 2);
    cv::putText(view, "person 91%", {20 + 30 * i, 34}, cv::FONT_HERSHEY_SIMPLEX, 0.55, {200, 100, 50}, 1);
  }
  std::vector<uchar> jpeg;
  cv::imencode(".jpg", view, jpeg, {cv::IMWRITE_JPEG_QUALITY, 75});
  return std::string(jpeg.begin(), jpeg.end());
}

/// The frame as the stream sends it now: one JPEG with no boxes (the web UI draws them).
std::string encode_plain(const UserImageRawFrame& image) {
  std::vector<uchar> jpeg;
  cv::imencode(".jpg", image_view(image), jpeg, {cv::IMWRITE_JPEG_QUALITY, 75});
  return std::string(jpeg.begin(), jpeg.end());
}

Awaitable<void> bench(int n) {
  for (auto [w, h] : {std::pair{640, 480}, std::pair{1920, 1080}}) {
    cv::Mat mat = synthetic_frame(w, h);
    auto frame = make_user_image(mat, "BGR", "user");
    auto out = std::make_shared<OutputImageRawFrame>(frame->image, frame->size, std::string("BGR"));
    std::cout << "\n" << w << "x" << h << " BGR, " << std::fixed << std::setprecision(2) << frame->image.size() / 1e6
              << " MB raw, median of " << n << " runs (ms)\n";
    auto row = [](const char* name, double ms, const std::string& note = {}) {
      std::cout << "  " << std::left << std::setw(46) << name << std::right << std::setw(8) << ms << "  " << note << "\n";
    };

    double copy = median_ms(n, [&] { auto f = make_user_image(mat, "BGR", "user"); });
    double clone = median_ms(n, [&] { auto f = frame->clone(); });
    double render = median_ms(n, [&] { render_with_boxes(*frame, 5); });
    double enc95 = median_ms(n, [&] { encode_image(frame->image, frame->size, frame->format); });
    double plain = median_ms(n, [&] { encode_plain(*frame); });
    row("Mat -> frame (set_image copy)", copy);
    row("frame->clone() (pixels copied)", clone);
    row("render: clone Mat, draw 5 boxes, JPEG q75", render);
    row("encode_image (JPEG q95): detector, each question", enc95);
    row("plain JPEG q75 (no boxes)", plain);

    std::vector<double> fit;
    for (int i = 0; i < n + 1; ++i) {
      auto a = Clock::now();
      co_await fit_output_image(out, {w / 2, h / 2});
      if (i) fit.push_back(std::chrono::duration<double, std::milli>(Clock::now() - a).count());
    }
    std::sort(fit.begin(), fit.end());
    row("fit_output_image to half size", fit[fit.size() / 2]);

    row("per sampled frame, before (copy + render + detector)", copy + render + enc95, "2 encodes per frame");
    row("per sampled frame, after (copy + one plain JPEG)", copy + plain, "1 encode per frame");
  }
}

}  // namespace

int main(int argc, char** argv) {
  int n = argc > 1 ? std::max(1, std::stoi(argv[1])) : 100;
  run_main([n] { return bench(n); });
  return 0;
}
