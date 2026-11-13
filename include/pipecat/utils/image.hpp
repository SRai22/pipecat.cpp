#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "pipecat/frames/frames.hpp"
#include "pipecat/utils/asyncio.hpp"
#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// True when pipecat was built with OpenCV (`PIPECAT_WITH_OPENCV`). Without it, raw pixels can be neither
/// encoded nor resized; already-encoded images still pass through.
bool image_processing_available();

struct EncodedImage {
  std::string data;
  std::string mime_type;
};

/// Encodes an image for a model to look at.
///
/// `format` is either a MIME type (`image/jpeg`) or a bare encoded name (`jpeg`, `png`), both already
/// encoded, so the bytes are kept; or a pixel format (`RGB`, `BGR`, `RGBA`, `BGRA`, `L`) naming raw pixels,
/// which are encoded as JPEG. Raw pixels are taken as RGB when `format` is empty. Blocks while encoding:
/// call it from a thread (see `to_thread`).
///
/// Throws `std::invalid_argument` when the byte count does not match `size` and `format`, and
/// `std::runtime_error` for raw pixels when built without OpenCV.
EncodedImage encode_image(const std::string& image, std::pair<int, int> size, const std::optional<std::string>& format);

/// Resizes raw pixels (same formats as `encode_image`) and returns the new bytes. Throws as `encode_image`.
std::string resize_image(const std::string& image, std::pair<int, int> size, const std::string& format,
                         std::pair<int, int> to);

/// The frame to send for a transport whose video is `desired` pixels. Returns `frame` itself when it is
/// already that size, has no pixel format, or cannot be resized (no OpenCV); otherwise a resized copy,
/// leaving `frame` untouched for the other holders. The resize runs on a background thread.
Awaitable<std::shared_ptr<OutputImageRawFrame>> fit_output_image(std::shared_ptr<OutputImageRawFrame> frame,
                                                                  std::pair<int, int> desired);

}  // namespace pipecat::inline PIPECAT_ABI_NAMESPACE
