// Pipecat's protobuf wire format (frames.proto), used by the JS/Python clients.
#pragma once

#include "pipecat/serializers/base_serializer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Serializes TextFrame, OutputAudioRawFrame, TranscriptionFrame,
/// InterruptionFrame and transport messages (as JSON MessageFrames), and
/// deserializes their input counterparts. The protobuf encoding is written
/// by hand; no protobuf runtime is needed.
class ProtobufFrameSerializer : public FrameSerializer {
 public:
  ProtobufFrameSerializer() : FrameSerializer({.ignore_rtvi_messages = false}) {}
  Awaitable<std::optional<SerializedFrame>> serialize(FramePtr frame) override;
  Awaitable<FramePtr> deserialize(const SerializedFrame& data) override;
};

}  // namespace pipecat
