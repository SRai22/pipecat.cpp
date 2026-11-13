#include <boost/test/unit_test.hpp>

#include <memory>
#include <string>
#include <vector>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/transports/base_output.hpp"
#include "pipecat/utils/image.hpp"
#include "pipecat/utils/string.hpp"

#ifdef PIPECAT_WITH_OPENCV
#include <opencv2/imgcodecs.hpp>

#include "pipecat/utils/image_cv.hpp"
#endif

using namespace pipecat;
namespace json = boost::json;

namespace {

/// A solid-colour RGB image.
std::string solid_rgb(int width, int height, unsigned char r, unsigned char g, unsigned char b) {
  std::string out;
  for (int i = 0; i < width * height; ++i) out += {static_cast<char>(r), static_cast<char>(g), static_cast<char>(b)};
  return out;
}

/// Records the video frames it is asked to write.
class VideoOutputTransport : public BaseOutputTransport {
 public:
  VideoOutputTransport()
      : BaseOutputTransport(TransportParams{.video_out_enabled = true, .video_out_width = 8, .video_out_height = 6},
                            {}, "VideoOutputTransport") {}
  std::vector<std::shared_ptr<OutputImageRawFrame>> written;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override {
    co_await BaseOutputTransport::start(frame);
    co_await set_transport_ready(frame);
  }
  Awaitable<bool> write_video_frame(std::shared_ptr<OutputImageRawFrame> frame) override {
    written.push_back(frame);
    co_return true;
  }
};

/// Asks for an image with a function call on its first inference, answers with text afterwards.
class VisionLLM : public LLMService {
 public:
  VisionLLM() : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "VisionLLM") {}
  int inferences = 0;

  /// What a `get_image` tool does: ask the transport for the user's camera, handing it the call's callback.
  Awaitable<void> request_image(FunctionCallParams& params) {
    auto request = std::make_shared<UserImageRequestFrame>();
    request->user_id = "user";
    request->text = "What do you see?";
    request->append_to_context = true;
    request->function_name = params.function_name;
    request->tool_call_id = params.tool_call_id;
    request->result_callback = params.result_callback;
    co_await push_frame(request, FrameDirection::Upstream);
  }

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    ++inferences;
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    if (inferences == 1) {
      std::vector<FunctionCallFromLLM> calls{{"get_image", "call_1", json::object{}, context}};
      co_await run_function_calls(std::move(calls));
    } else {
      co_await push_llm_text("A red square.");
    }
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }
};

/// Stands in for a camera transport: answers an image request with the next frame, attached to the request.
class FakeCamera : public FrameProcessor {
 public:
  FakeCamera() : FrameProcessor({}, "FakeCamera") {}
  int requests = 0;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto request = frame_ptr_cast<UserImageRequestFrame>(frame)) {
      ++requests;
      auto image = std::make_shared<UserImageRawFrame>("JPEGBYTES", std::make_pair(4, 4), std::string("image/jpeg"));
      image->user_id = request->user_id;
      image->text = request->text;
      image->append_to_context = request->append_to_context;
      image->request = request;
      co_await push_frame(image, FrameDirection::Downstream);
    } else {
      co_await push_frame(frame, direction);
    }
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(image)

BOOST_AUTO_TEST_CASE(a_vision_call_finishes_with_its_image_and_runs_the_llm_once) {
  auto context = std::make_shared<LLMContext>(
      json::array{json::object{{"role", "user"}, {"content", "What do you see?"}}});
  LLMContextAggregatorPair pair(context);
  auto camera = std::make_shared<FakeCamera>();
  auto llm = std::make_shared<VisionLLM>();
  llm->register_function("get_image", [llm = llm.get()](FunctionCallParams& p) { return llm->request_image(p); });
  auto pipeline =
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{camera, pair.user(), llm, pair.assistant()});
  run_sync(run_test(pipeline, {.frames_to_send = {std::make_shared<LLMRunFrame>(), std::make_shared<SleepFrame>(0.5)}}));

  BOOST_TEST(camera->requests == 1);
  BOOST_TEST(llm->inferences == 2);
  // user, assistant tool_calls, tool result, the image, assistant text
  BOOST_REQUIRE_EQUAL(context->messages().size(), 5u);
  auto& tool = context->messages()[2].as_object();
  BOOST_TEST(tool.at("role").as_string() == "tool");
  BOOST_TEST(tool.at("tool_call_id").as_string() == "call_1");
  BOOST_TEST(tool.at("content").as_string() == "COMPLETED");
  auto& content = context->messages()[3].as_object().at("content").as_array();
  BOOST_REQUIRE_EQUAL(content.size(), 2u);
  BOOST_TEST(content[0].as_object().at("text").as_string() == "What do you see?");
  BOOST_TEST(content[1].as_object().at("image_url").as_object().at("url").as_string() ==
             "data:image/jpeg;base64," + base64_encode("JPEGBYTES"));
  BOOST_TEST(context->messages()[4].as_object().at("content").as_string() == "A red square.");
}

BOOST_AUTO_TEST_CASE(an_image_is_added_to_the_context_only_when_it_asks_to_be) {
  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair pair(context);
  auto unasked = std::make_shared<UserImageRawFrame>("JPEGBYTES", std::make_pair(4, 4), std::string("image/jpeg"));
  unasked->run_llm = false;
  auto asked = std::make_shared<UserImageRawFrame>("JPEGBYTES", std::make_pair(4, 4), std::string("image/jpeg"));
  asked->append_to_context = true;
  asked->run_llm = false;
  // Its request names a call that is not running, so it is not held back for one.
  asked->request = std::make_shared<UserImageRequestFrame>();
  asked->request->tool_call_id = "gone";
  run_sync(run_test(std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.assistant()}),
                    {.frames_to_send = {unasked, asked, std::make_shared<SleepFrame>(0.2)}}));
  BOOST_TEST(context->messages().size() == 1u);
}

BOOST_AUTO_TEST_CASE(encoded_images_keep_their_bytes) {
  auto png = encode_image("bytes", {1, 1}, std::string("image/png"));
  BOOST_TEST(png.data == "bytes");
  BOOST_TEST(png.mime_type == "image/png");
  auto jpg = encode_image("bytes", {1, 1}, std::string("jpg"));
  BOOST_TEST(jpg.mime_type == "image/jpeg");
}

#ifdef PIPECAT_WITH_OPENCV

BOOST_AUTO_TEST_CASE(raw_rgb_becomes_a_jpeg_with_its_colours) {
  BOOST_TEST(image_processing_available());
  auto encoded = encode_image(solid_rgb(16, 16, 255, 0, 0), {16, 16}, std::string("RGB"));
  BOOST_TEST(encoded.mime_type == "image/jpeg");
  BOOST_REQUIRE(encoded.data.size() > 2u);
  BOOST_TEST(static_cast<unsigned char>(encoded.data[0]) == 0xFF);
  BOOST_TEST(static_cast<unsigned char>(encoded.data[1]) == 0xD8);

  // OpenCV decodes to BGR: a red RGB image must come back with red in the last channel.
  std::vector<uchar> bytes(encoded.data.begin(), encoded.data.end());
  cv::Mat decoded = cv::imdecode(bytes, cv::IMREAD_COLOR);
  BOOST_REQUIRE(!decoded.empty());
  BOOST_TEST(decoded.cols == 16);
  auto px = decoded.at<cv::Vec3b>(8, 8);
  BOOST_TEST(px[2] > 200);
  BOOST_TEST(px[0] < 60);
  BOOST_TEST(px[1] < 60);
}

BOOST_AUTO_TEST_CASE(alpha_and_gray_formats_encode) {
  std::string rgba;
  for (int i = 0; i < 4; ++i) rgba += {0, 0, static_cast<char>(255), static_cast<char>(128)};
  BOOST_TEST(encode_image(rgba, {2, 2}, std::string("RGBA")).mime_type == "image/jpeg");
  BOOST_TEST(encode_image(std::string(4, '\x80'), {2, 2}, std::string("L")).mime_type == "image/jpeg");
}

BOOST_AUTO_TEST_CASE(a_wrong_byte_count_is_rejected) {
  BOOST_CHECK_THROW(encode_image("abc", {2, 2}, std::string("RGB")), std::invalid_argument);
  BOOST_CHECK_THROW(encode_image(std::string(12, 'x'), {2, 2}, std::string("HSV")), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(mat_views_and_copies_frames) {
  ImageRawFrame frame(solid_rgb(4, 3, 10, 20, 30), {4, 3}, std::string("RGB"));
  cv::Mat view = image_view(frame);
  BOOST_TEST(view.cols == 4);
  BOOST_TEST(view.rows == 3);
  BOOST_TEST(view.channels() == 3);
  // A view of the frame's bytes, in the frame's channel order.
  BOOST_TEST(reinterpret_cast<const char*>(view.data) == frame.image.data());
  BOOST_TEST(view.at<cv::Vec3b>(1, 1)[0] == 10);
  BOOST_TEST(view.at<cv::Vec3b>(1, 1)[2] == 30);

  ImageRawFrame copy;
  cv::Mat gray(2, 5, CV_8UC1, cv::Scalar(7));
  set_image(copy, gray, "L");
  BOOST_TEST(copy.size.first == 5);
  BOOST_TEST(copy.size.second == 2);
  BOOST_TEST(*copy.format == "L");
  BOOST_TEST(copy.image == std::string(10, '\7'));
  // A sub-matrix is not contiguous; it must still copy row by row.
  cv::Mat roi = view(cv::Rect(1, 0, 2, 2));
  ImageRawFrame cropped;
  set_image(cropped, roi, "RGB");
  BOOST_TEST(cropped.image.size() == 12u);
  BOOST_TEST(static_cast<unsigned char>(cropped.image[0]) == 10);

  BOOST_CHECK_THROW(set_image(copy, gray, "RGB"), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(output_transport_resizes_to_the_video_size) {
  auto out = std::make_shared<VideoOutputTransport>();
  auto small = std::make_shared<OutputImageRawFrame>(solid_rgb(4, 4, 0, 255, 0), std::make_pair(4, 4), std::string("RGB"));
  auto fits = std::make_shared<OutputImageRawFrame>(solid_rgb(8, 6, 0, 0, 255), std::make_pair(8, 6), std::string("RGB"));
  auto opaque = std::make_shared<OutputImageRawFrame>("not pixels", std::make_pair(4, 4), std::nullopt);
  run_sync(run_test(out, {.frames_to_send = {small, fits, opaque, std::make_shared<SleepFrame>(0.2)}}));

  BOOST_REQUIRE_EQUAL(out->written.size(), 3u);
  BOOST_TEST((out->written[0]->size == std::make_pair(8, 6)));
  BOOST_TEST(out->written[0]->image.size() == 8u * 6u * 3u);
  BOOST_TEST(static_cast<unsigned char>(out->written[0]->image[1]) == 255);  // still green
  BOOST_TEST((small->size == std::make_pair(4, 4)));                              // the original is untouched
  BOOST_TEST(out->written[1] == fits);                                          // already the right size
  BOOST_TEST(out->written[2] == opaque);                                        // no format: sent as is
}

BOOST_AUTO_TEST_CASE(a_user_image_reaches_the_context_as_a_jpeg) {
  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair pair(context);
  auto frame = std::make_shared<UserImageRawFrame>(solid_rgb(8, 8, 0, 0, 255), std::make_pair(8, 8), std::string("RGB"));
  frame->text = "what is this?";
  frame->append_to_context = true;
  frame->run_llm = false;
  run_sync(run_test(std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{pair.assistant()}),
                    {.frames_to_send = {frame, std::make_shared<SleepFrame>(0.2)}}));

  BOOST_REQUIRE_EQUAL(context->messages().size(), 1u);
  auto& content = context->messages()[0].as_object().at("content").as_array();
  BOOST_REQUIRE_EQUAL(content.size(), 2u);
  BOOST_TEST(content[0].as_object().at("text").as_string() == "what is this?");
  auto url = std::string(content[1].as_object().at("image_url").as_object().at("url").as_string());
  BOOST_TEST(url.starts_with("data:image/jpeg;base64,/9j/"));  // "/9j/" is a base64 JPEG header
}

#else

BOOST_AUTO_TEST_CASE(raw_pixels_need_opencv) {
  BOOST_TEST(!image_processing_available());
  BOOST_CHECK_THROW(encode_image(solid_rgb(2, 2, 1, 2, 3), {2, 2}, std::string("RGB")), std::runtime_error);
}

#endif

BOOST_AUTO_TEST_SUITE_END()
