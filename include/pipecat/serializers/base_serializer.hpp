// Frame serializers convert frames to and from a transport's wire format.
#pragma once

#include <optional>
#include <string>

#include "pipecat/frames/frames.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A serialized frame: text (JSON) or binary.
struct SerializedFrame {
  bool binary = false;
  std::string data;
};

struct FrameSerializerParams {
  /// Drop RTVI protocol messages (telephony streams can't carry them).
  bool ignore_rtvi_messages = true;
};

class FrameSerializer {
 public:
  using Params = FrameSerializerParams;

  explicit FrameSerializer(Params params = {}) : params_(params) {}
  virtual ~FrameSerializer() = default;

  virtual Awaitable<void> setup(const FrameProcessorSetup& setup) { co_return; }
  /// The wire form of `frame`, or nullopt if it isn't sent.
  virtual Awaitable<std::optional<SerializedFrame>> serialize(FramePtr frame) = 0;
  /// The frame for a message from the wire, or nullptr.
  virtual Awaitable<FramePtr> deserialize(const SerializedFrame& data) = 0;

  /// Whether `frame` is an RTVI message this serializer drops.
  bool should_ignore_frame(const FramePtr& frame) const;

 protected:
  Params params_;
};

}  // namespace pipecat
