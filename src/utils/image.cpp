#include "pipecat/utils/image.hpp"

#include <algorithm>
#include <stdexcept>

#include "pipecat/utils/logger.hpp"

#ifdef PIPECAT_WITH_OPENCV
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "pipecat/utils/image_cv.hpp"
#endif

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

/// A MIME type or a bare name of an encoded format, as opposed to a pixel format.
bool is_encoded_format(const std::string& format) {
  if (format.starts_with("image/")) return true;
  return format == "jpeg" || format == "jpg" || format == "png" || format == "webp" || format == "gif";
}

/// An already-encoded image: its bytes with the MIME type its format names.
EncodedImage keep_encoded(const std::string& image, const std::string& format) {
  if (format.starts_with("image/")) return {image, format};
  return {image, "image/" + std::string(format == "jpg" ? "jpeg" : format)};
}

}  // namespace

#ifdef PIPECAT_WITH_OPENCV

namespace {

struct PixelLayout {
  int channels;
  int to_bgr;  ///< cv::cvtColor code to BGR, or -1 when imencode takes the layout as is.
};

PixelLayout pixel_layout(const std::string& format) {
  if (format == "RGB") return {3, cv::COLOR_RGB2BGR};
  if (format == "BGR") return {3, -1};
  if (format == "RGBA") return {4, cv::COLOR_RGBA2BGR};
  if (format == "BGRA") return {4, cv::COLOR_BGRA2BGR};
  if (format == "L") return {1, -1};
  throw std::invalid_argument("unsupported pixel format '" + format + "'");
}

int mat_type(int channels) { return CV_MAKETYPE(CV_8U, channels); }

}  // namespace

bool image_processing_available() { return true; }

cv::Mat image_view(const std::string& image, std::pair<int, int> size, const std::string& format) {
  auto layout = pixel_layout(format);
  auto [width, height] = size;
  if (width <= 0 || height <= 0) throw std::invalid_argument("image size must be positive");
  size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(layout.channels);
  if (image.size() != expected) {
    throw std::invalid_argument("image has " + std::to_string(image.size()) + " bytes, " + format + " " +
                                std::to_string(width) + "x" + std::to_string(height) + " needs " +
                                std::to_string(expected));
  }
  return cv::Mat(height, width, mat_type(layout.channels), const_cast<char*>(image.data()));
}

cv::Mat image_view(const ImageRawFrame& frame) {
  return image_view(frame.image, frame.size, frame.format.value_or("RGB"));
}

void set_image(ImageRawFrame& frame, const cv::Mat& mat, const std::string& format) {
  auto layout = pixel_layout(format);
  if (mat.empty() || mat.depth() != CV_8U || mat.channels() != layout.channels) {
    throw std::invalid_argument("Mat must be a non-empty 8-bit image with " + std::to_string(layout.channels) +
                                " channel(s) for format " + format);
  }
  cv::Mat packed = mat.isContinuous() ? mat : mat.clone();
  frame.image.assign(reinterpret_cast<const char*>(packed.data), packed.total() * packed.elemSize());
  frame.size = {packed.cols, packed.rows};
  frame.format = format;
}

std::shared_ptr<UserImageRawFrame> make_user_image(const cv::Mat& mat, const std::string& format,
                                                   std::string user_id, std::optional<std::string> text,
                                                   std::optional<bool> append_to_context) {
  auto frame = std::make_shared<UserImageRawFrame>();
  set_image(*frame, mat, format);
  frame->user_id = std::move(user_id);
  frame->text = std::move(text);
  frame->append_to_context = append_to_context;
  return frame;
}

std::shared_ptr<OutputImageRawFrame> make_output_image(const cv::Mat& mat, const std::string& format) {
  auto frame = std::make_shared<OutputImageRawFrame>();
  set_image(*frame, mat, format);
  return frame;
}

EncodedImage encode_image(const std::string& image, std::pair<int, int> size,
                          const std::optional<std::string>& format) {
  if (format && is_encoded_format(*format)) return keep_encoded(image, *format);
  std::string pixels = format.value_or("RGB");
  auto layout = pixel_layout(pixels);
  cv::Mat mat = image_view(image, size, pixels);
  cv::Mat bgr;
  if (layout.to_bgr >= 0) {
    cv::cvtColor(mat, bgr, layout.to_bgr);
  } else {
    bgr = mat;
  }
  std::vector<uchar> jpeg;
  if (!cv::imencode(".jpg", bgr, jpeg)) throw std::runtime_error("JPEG encoding failed");
  return {std::string(reinterpret_cast<const char*>(jpeg.data()), jpeg.size()), "image/jpeg"};
}

std::string resize_image(const std::string& image, std::pair<int, int> size, const std::string& format,
                         std::pair<int, int> to) {
  if (to.first <= 0 || to.second <= 0) throw std::invalid_argument("resize target must be positive");
  cv::Mat source = image_view(image, size, format);
  // Resize straight into the string: OpenCV writes into a destination of the right size and type as it is.
  std::string out(static_cast<size_t>(to.first) * static_cast<size_t>(to.second) * static_cast<size_t>(source.channels()), '\0');
  cv::Mat target(to.second, to.first, source.type(), out.data());
  cv::resize(source, target, target.size(), 0, 0, cv::INTER_CUBIC);
  return out;
}

#else

bool image_processing_available() { return false; }

EncodedImage encode_image(const std::string& image, std::pair<int, int>, const std::optional<std::string>& format) {
  if (format && is_encoded_format(*format)) return keep_encoded(image, *format);
  throw std::runtime_error("encoding raw pixels needs pipecat built with PIPECAT_WITH_OPENCV");
}

std::string resize_image(const std::string&, std::pair<int, int>, const std::string&, std::pair<int, int>) {
  throw std::runtime_error("resizing needs pipecat built with PIPECAT_WITH_OPENCV");
}

#endif

Awaitable<std::shared_ptr<OutputImageRawFrame>> fit_output_image(std::shared_ptr<OutputImageRawFrame> frame,
                                                                  std::pair<int, int> desired) {
  // Without a format the bytes can't be decoded, so the frame goes out as it is.
  if (!frame->format || is_encoded_format(*frame->format) || frame->size == desired ||
      !image_processing_available()) {
    co_return frame;
  }
  std::shared_ptr<OutputImageRawFrame> fitted;
  try {
    // The frame is shared and not changed, so the thread reads its pixels in place.
    auto resized = co_await to_thread([frame, desired] {
      return resize_image(frame->image, frame->size, *frame->format, desired);
    });
    fitted = std::dynamic_pointer_cast<OutputImageRawFrame>(frame->clone());
    fitted->image = std::move(resized);
    fitted->size = desired;
  } catch (const std::invalid_argument& e) {
    logger::warning("Not resizing a video frame: {}", e.what());
    co_return frame;
  }
  co_return fitted;
}

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
