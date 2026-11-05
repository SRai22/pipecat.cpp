#include <cstdint>
#include <stdexcept>

#include "pipecat/serializers/base_serializer.hpp"
#include "pipecat/serializers/protobuf.hpp"
#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

bool FrameSerializer::should_ignore_frame(const FramePtr& frame) const {
  if (!params_.ignore_rtvi_messages) return false;
  const json::value* message = nullptr;
  if (auto* m = frame_cast<OutputTransportMessageFrame>(frame)) message = &m->message;
  if (auto* m = frame_cast<OutputTransportMessageUrgentFrame>(frame)) message = &m->message;
  if (!message || !message->is_object()) return false;
  auto* label = message->as_object().if_contains("label");
  return label && label->is_string() && label->as_string() == "rtvi-ai";
}

namespace {

//
// Minimal protobuf wire encoding.
//

void put_varint(std::string& out, uint64_t v) {
  while (v >= 0x80) {
    out += static_cast<char>((v & 0x7F) | 0x80);
    v >>= 7;
  }
  out += static_cast<char>(v);
}

void put_tag(std::string& out, int field, int wire_type) { put_varint(out, (static_cast<uint64_t>(field) << 3) | wire_type); }

void put_uint(std::string& out, int field, uint64_t v) {
  if (v == 0) return;  // proto3 default
  put_tag(out, field, 0);
  put_varint(out, v);
}

void put_bytes(std::string& out, int field, std::string_view v) {
  if (v.empty()) return;
  put_tag(out, field, 2);
  put_varint(out, v.size());
  out.append(v);
}

/// Reads fields of one message: field number -> (varint value | bytes).
struct ProtoReader {
  std::string_view data;
  size_t pos = 0;

  uint64_t varint() {
    uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      if (pos >= data.size()) throw std::runtime_error("truncated varint");
      auto b = static_cast<uint8_t>(data[pos++]);
      v |= static_cast<uint64_t>(b & 0x7F) << shift;
      if (!(b & 0x80)) return v;
    }
    throw std::runtime_error("varint too long");
  }

  /// Calls fn(field, wire_type, varint, bytes) for each field.
  template <typename F>
  void each(F fn) {
    while (pos < data.size()) {
      auto key = varint();
      int field = static_cast<int>(key >> 3), wire = static_cast<int>(key & 7);
      if (wire == 0) {
        fn(field, wire, varint(), std::string_view());
      } else if (wire == 2) {
        auto len = varint();
        if (pos + len > data.size()) throw std::runtime_error("truncated field");
        fn(field, wire, 0, data.substr(pos, len));
        pos += len;
      } else if (wire == 1) {
        pos += 8;
      } else if (wire == 5) {
        pos += 4;
      } else {
        throw std::runtime_error("unsupported wire type");
      }
    }
  }
};

enum : int { FRAME_TEXT = 1, FRAME_AUDIO = 2, FRAME_TRANSCRIPTION = 3, FRAME_MESSAGE = 4, FRAME_INTERRUPTION = 5 };

}  // namespace

Awaitable<std::optional<SerializedFrame>> ProtobufFrameSerializer::serialize(FramePtr frame) {
  std::string inner;
  int which = 0;
  if (is_any<OutputTransportMessageFrame, OutputTransportMessageUrgentFrame>(frame)) {
    if (should_ignore_frame(frame)) co_return std::nullopt;
    auto* m = frame_cast<OutputTransportMessageFrame>(frame);
    auto* u = frame_cast<OutputTransportMessageUrgentFrame>(frame);
    put_bytes(inner, 1, json::serialize(m ? m->message : u->message));
    which = FRAME_MESSAGE;
  } else if (auto* t = frame_cast<TranscriptionFrame>(frame)) {
    put_uint(inner, 1, t->id);
    put_bytes(inner, 2, t->name());
    put_bytes(inner, 3, t->text);
    put_bytes(inner, 4, t->user_id);
    put_bytes(inner, 5, t->timestamp);
    which = FRAME_TRANSCRIPTION;
  } else if (auto* a = frame_cast<OutputAudioRawFrame>(frame)) {
    put_uint(inner, 1, a->id);
    put_bytes(inner, 2, frame->name());
    put_bytes(inner, 3, a->audio);
    put_uint(inner, 4, static_cast<uint64_t>(a->sample_rate));
    put_uint(inner, 5, static_cast<uint64_t>(a->num_channels));
    if (frame->pts) {
      put_tag(inner, 6, 0);
      put_varint(inner, static_cast<uint64_t>(*frame->pts));
    }
    which = FRAME_AUDIO;
  } else if (is<InterruptionFrame>(frame)) {
    put_uint(inner, 1, frame->id);
    put_bytes(inner, 2, frame->name());
    which = FRAME_INTERRUPTION;
  } else if (auto* tf = frame_cast<TextFrame>(frame); tf && !is<InterimTranscriptionFrame>(frame)) {
    put_uint(inner, 1, frame->id);
    put_bytes(inner, 2, frame->name());
    put_bytes(inner, 3, tf->text);
    which = FRAME_TEXT;
  } else {
    co_return std::nullopt;
  }
  std::string out;
  put_tag(out, which, 2);
  put_varint(out, inner.size());
  out += inner;
  co_return SerializedFrame{true, std::move(out)};
}

Awaitable<FramePtr> ProtobufFrameSerializer::deserialize(const SerializedFrame& data) {
  FramePtr result;
  try {
    ProtoReader outer{data.data};
    outer.each([&](int which, int wire, uint64_t, std::string_view bytes) {
      if (wire != 2) return;
      ProtoReader r{bytes};
      std::map<int, std::string> strings;
      std::map<int, uint64_t> ints;
      r.each([&](int field, int w, uint64_t v, std::string_view b) {
        if (w == 0) ints[field] = v;
        if (w == 2) strings[field] = std::string(b);
      });
      switch (which) {
        case FRAME_TEXT: result = std::make_shared<TextFrame>(strings[3]); break;
        case FRAME_AUDIO: {
          auto f = std::make_shared<InputAudioRawFrame>(strings[3], static_cast<int>(ints[4]),
                                                        ints[5] ? static_cast<int>(ints[5]) : 1);
          if (ints.contains(6)) f->pts = static_cast<int64_t>(ints[6]);
          result = f;
          break;
        }
        case FRAME_TRANSCRIPTION:
          result = std::make_shared<TranscriptionFrame>(strings[3], strings[4], strings[5]);
          break;
        case FRAME_MESSAGE: {
          boost::system::error_code ec;
          auto msg = json::parse(strings[1], ec);
          if (ec) {
            logger::error("Error parsing MessageFrame data: {}", ec.message());
          } else {
            result = std::make_shared<InputTransportMessageFrame>(std::move(msg));
          }
          break;
        }
        case FRAME_INTERRUPTION: result = std::make_shared<InterruptionFrame>(); break;
        default: logger::error("Unable to deserialize a valid frame"); break;
      }
    });
  } catch (const std::exception& e) {
    logger::error("ProtobufFrameSerializer: invalid data: {}", e.what());
    result = nullptr;
  }
  co_return result;
}

}  // namespace pipecat
