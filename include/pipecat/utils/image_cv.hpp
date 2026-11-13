// OpenCV views of image frames. Needs OpenCV headers and a pipecat built with PIPECAT_WITH_OPENCV
// (linking fails otherwise). Frames keep their pixels as bytes, so frames.hpp stays free of OpenCV.
#pragma once

#include <opencv2/core.hpp>
#include <string>
#include <utility>

#include "pipecat/frames/frames.hpp"
#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A Mat over raw pixel bytes, without copying. `format` is `RGB`, `BGR`, `RGBA`, `BGRA` or `L`; the Mat
/// keeps that channel order (an `RGB` frame is a 3-channel Mat holding R, G, B), so convert with
/// `cv::cvtColor` before calling OpenCV functions that expect BGR. The Mat points into `image`: treat it as
/// read-only, and keep the bytes alive and unchanged while it is in use (`clone()` it to own the pixels).
/// Throws `std::invalid_argument` for an unknown format or a byte count that does not match `size`.
cv::Mat image_view(const std::string& image, std::pair<int, int> size, const std::string& format);

/// `image_view` of a frame; a frame with no `format` is taken as `RGB`.
cv::Mat image_view(const ImageRawFrame& frame);

/// Copies an 8-bit Mat into the frame as raw pixels, setting `image`, `size` and `format`. The Mat's channel
/// count must match `format` (see `image_view`); throws `std::invalid_argument` otherwise.
void set_image(ImageRawFrame& frame, const cv::Mat& mat, const std::string& format);

/// A frame for the pipeline from a Mat (copied; `format` as in `image_view`): the entry point for any
/// source that produces Mats (`cv::VideoCapture`, a decoder, a renderer), whatever transport is in use.
/// Set `append_to_context` for an image the LLM should see. Throws `std::invalid_argument` as `set_image`.
std::shared_ptr<UserImageRawFrame> make_user_image(const cv::Mat& mat, const std::string& format,
                                                   std::string user_id = {},
                                                   std::optional<std::string> text = std::nullopt,
                                                   std::optional<bool> append_to_context = std::nullopt);

/// A frame for an output transport to show, from a Mat (copied).
std::shared_ptr<OutputImageRawFrame> make_output_image(const cv::Mat& mat, const std::string& format);

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
