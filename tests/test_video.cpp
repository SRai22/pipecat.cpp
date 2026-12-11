#include <boost/test/unit_test.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/video_in_sampler.hpp"

#ifdef PIPECAT_WITH_OPENCV
#include <opencv2/imgcodecs.hpp>

#include "pipecat/processors/video/video_capture_processor.hpp"
#include "pipecat/utils/image_cv.hpp"
#endif

using namespace pipecat;
namespace json = boost::json;

namespace {

/// How many of the frames arriving every `period` seconds for `secs` seconds are passed on.
int passed(VideoInSampler& sampler, double period, double secs) {
  int n = 0;
  for (double t = 0; t < secs - 1e-9; t += period) n += sampler.sample(t).due;
  return n;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(video)

BOOST_AUTO_TEST_CASE(sampler_passes_every_frame_without_a_framerate) {
  VideoInSampler sampler(std::nullopt);
  BOOST_TEST(passed(sampler, 1.0 / 30, 1.0) == 30);
}

BOOST_AUTO_TEST_CASE(sampler_framerate_zero_passes_only_requested_frames) {
  VideoInSampler sampler(0);
  BOOST_TEST(!sampler.sample(0.0).due);
  auto request = std::make_shared<UserImageRequestFrame>();
  sampler.add_request(request);
  auto decision = sampler.sample(0.1);
  BOOST_TEST(decision.due);
  BOOST_TEST(decision.request == request);
  BOOST_TEST(!sampler.sample(0.2).due);
  // Taken requests are not answered by a later frame.
  sampler.add_request(request);
  BOOST_TEST(sampler.take_requests().size() == 1u);
  BOOST_TEST(!sampler.sample(0.3).due);
}

BOOST_AUTO_TEST_CASE(sampler_keeps_its_rate_on_a_faster_stream) {
  VideoInSampler sampler(2);
  // 30 fps for 5 s at 2 per second: 10 frames, give or take the schedule's first frame.
  int n = passed(sampler, 1.0 / 30, 5.0);
  BOOST_TEST(n >= 10);
  BOOST_TEST(n <= 11);
}

BOOST_AUTO_TEST_CASE(sampler_passes_every_frame_of_a_slower_stream) {
  VideoInSampler sampler(30);
  BOOST_TEST(passed(sampler, 1.0 / 10, 2.0) == 20);
}

BOOST_AUTO_TEST_CASE(sampler_request_is_answered_at_once_and_restarts_the_schedule) {
  VideoInSampler sampler(1);
  BOOST_TEST(sampler.sample(0.0).due);
  BOOST_TEST(!sampler.sample(0.3).due);
  sampler.add_request(std::make_shared<UserImageRequestFrame>());
  BOOST_TEST(sampler.sample(0.4).due);    // answers the request
  BOOST_TEST(!sampler.sample(1.0).due);   // the schedule restarted at 0.4: next at 1.4
  BOOST_TEST(sampler.sample(1.4).due);
}

BOOST_AUTO_TEST_CASE(sampler_does_not_burst_after_a_stall) {
  VideoInSampler sampler(2);
  BOOST_TEST(sampler.sample(0.0).due);
  BOOST_TEST(sampler.sample(10.0).due);    // after the stall: one frame
  BOOST_TEST(!sampler.sample(10.05).due);  // not a burst catching up
  BOOST_TEST(sampler.sample(10.5).due);
}

#ifdef PIPECAT_WITH_OPENCV

namespace {

/// Writes `count` 4x4 PNGs, frame i with blue channel i, and returns the sequence pattern.
struct ImageSequence {
  explicit ImageSequence(int count) {
    dir = std::filesystem::temp_directory_path() / ("pipecat_video_test_" + std::to_string(std::rand()));
    std::filesystem::create_directories(dir);
    for (int i = 0; i < count; ++i) {
      cv::Mat frame(4, 4, CV_8UC3, cv::Scalar(i, 0, 200));  // B, G, R
      cv::imwrite((dir / ("f_" + std::to_string(i) + ".png")).string(), frame);
    }
  }
  ~ImageSequence() { std::filesystem::remove_all(dir); }
  std::string pattern() const { return (dir / "f_%d.png").generic_string(); }
  std::filesystem::path dir;
};

std::vector<std::shared_ptr<UserImageRawFrame>> images_in(const RunTestResult& result) {
  std::vector<std::shared_ptr<UserImageRawFrame>> out;
  for (auto& f : result.down)
    if (auto image = frame_ptr_cast<UserImageRawFrame>(f)) out.push_back(image);
  return out;
}

}  // namespace

BOOST_AUTO_TEST_CASE(mats_become_frames) {
  cv::Mat bgr(2, 3, CV_8UC3, cv::Scalar(1, 2, 3));
  auto user = make_user_image(bgr, "BGR", "u1", std::string("look"), true);
  BOOST_TEST((user->size == std::make_pair(3, 2)));
  BOOST_TEST(*user->format == "BGR");
  BOOST_TEST(user->user_id == "u1");
  BOOST_TEST(*user->text == "look");
  BOOST_TEST(*user->append_to_context);
  BOOST_TEST(user->image.size() == 18u);
  BOOST_TEST(static_cast<int>(user->image[2]) == 3);  // R of the first pixel
  auto output = make_output_image(bgr, "BGR");
  BOOST_TEST(output->image == user->image);
  BOOST_CHECK_THROW(make_user_image(cv::Mat(2, 2, CV_32FC1), "L"), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(capture_pushes_every_frame_of_an_image_sequence) {
  ImageSequence sequence(3);
  VideoCaptureOptions options;
  options.source = sequence.pattern();
  options.framerate = std::nullopt;
  auto capture = std::make_shared<VideoCaptureProcessor>(options);
  auto result = run_sync(run_test(capture, {.frames_to_send = {std::make_shared<SleepFrame>(0.6)}}));

  auto images = images_in(result);
  BOOST_REQUIRE_EQUAL(images.size(), 3u);
  for (int i = 0; i < 3; ++i) {
    BOOST_TEST((images[i]->size == std::make_pair(4, 4)));
    BOOST_TEST(*images[i]->format == "BGR");
    BOOST_TEST(*images[i]->transport_source == "camera");
    BOOST_TEST(images[i]->user_id == "user");
    BOOST_TEST(static_cast<int>(static_cast<unsigned char>(images[i]->image[0])) == i);        // B
    BOOST_TEST(static_cast<int>(static_cast<unsigned char>(images[i]->image[2])) == 200);      // R
  }
}

BOOST_AUTO_TEST_CASE(capture_loops_a_file_when_asked) {
  ImageSequence sequence(3);
  VideoCaptureOptions options;
  options.source = sequence.pattern();
  options.framerate = std::nullopt;
  options.loop = true;
  auto capture = std::make_shared<VideoCaptureProcessor>(options);
  auto result = run_sync(run_test(capture, {.frames_to_send = {std::make_shared<SleepFrame>(0.6)}}));

  auto images = images_in(result);
  BOOST_REQUIRE_GT(images.size(), 6u);  // 3 frames, then again from the start
  for (size_t i = 0; i < images.size(); ++i)
    BOOST_TEST(static_cast<int>(static_cast<unsigned char>(images[i]->image[0])) == static_cast<int>(i % 3));
}

BOOST_AUTO_TEST_CASE(capture_answers_an_image_request_with_the_next_frame) {
  ImageSequence sequence(60);  // long enough to still be running when the request arrives
  VideoCaptureOptions options;
  options.source = sequence.pattern();  // framerate 0: only requested frames pass
  auto capture = std::make_shared<VideoCaptureProcessor>(options);
  auto request = std::make_shared<UserImageRequestFrame>();
  request->user_id = "user";
  request->text = "what is this?";
  request->append_to_context = true;
  int callbacks = 0;
  request->result_callback = [&](json::value, std::optional<FunctionCallResultProperties>) -> Awaitable<void> {
    ++callbacks;
    co_return;
  };
  auto result = run_sync(run_test(
      capture, {.frames_to_send = {std::make_shared<SleepFrame>(0.2), request, std::make_shared<SleepFrame>(0.4)}}));

  auto images = images_in(result);
  BOOST_REQUIRE_EQUAL(images.size(), 1u);
  BOOST_TEST(images[0]->request == request);
  BOOST_TEST(*images[0]->text == "what is this?");
  BOOST_TEST(*images[0]->append_to_context);
  BOOST_TEST(callbacks == 0);  // completing the call is the aggregator's job, once the image arrives
}

BOOST_AUTO_TEST_CASE(capture_without_a_source_fails_requests_and_reports_an_error) {
  VideoCaptureOptions options;
  options.source = std::string("no_such_dir/f_%d.png");
  auto capture = std::make_shared<VideoCaptureProcessor>(options);
  auto request = std::make_shared<UserImageRequestFrame>();
  request->user_id = "user";
  std::string error;
  request->result_callback = [&](json::value result, std::optional<FunctionCallResultProperties>) -> Awaitable<void> {
    error = std::string(result.as_object().at("error").as_string());
    co_return;
  };
  auto result = run_sync(run_test(capture, {.frames_to_send = {std::make_shared<SleepFrame>(0.2), request,
                                                               std::make_shared<SleepFrame>(0.2)}}));
  BOOST_TEST(!error.empty());
  bool saw_error = false;
  for (auto& f : result.up) saw_error |= is<ErrorFrame>(f);
  BOOST_TEST(saw_error);
  BOOST_TEST(images_in(result).empty());
}

BOOST_AUTO_TEST_CASE(capture_ignores_requests_for_other_users) {
  ImageSequence sequence(60);
  VideoCaptureOptions options;
  options.source = sequence.pattern();
  auto capture = std::make_shared<VideoCaptureProcessor>(options);
  auto request = std::make_shared<UserImageRequestFrame>();
  request->user_id = "someone_else";
  auto result = run_sync(run_test(
      capture, {.frames_to_send = {std::make_shared<SleepFrame>(0.2), request, std::make_shared<SleepFrame>(0.3)}}));
  BOOST_TEST(images_in(result).empty());
}

#endif

BOOST_AUTO_TEST_SUITE_END()
