#include "pipecat/testing/loopback_transport.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

namespace {

TransportParams default_params() {
  TransportParams p;
  p.audio_in_enabled = true;
  p.audio_out_enabled = true;
  p.audio_out_end_silence_secs = 0;
  return p;
}

}  // namespace

LoopbackInputTransport::LoopbackInputTransport(TransportParams params, LoopbackTransport& transport)
    : BaseInputTransport(std::move(params), {}, "LoopbackInputTransport"), transport_(transport) {}

Awaitable<void> LoopbackInputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseInputTransport::start(frame);
  co_await set_transport_ready(frame);
  co_await transport_.fire("on_client_connected");
}

LoopbackOutputTransport::LoopbackOutputTransport(TransportParams params, LoopbackTransport& transport)
    : BaseOutputTransport(std::move(params), {}, "LoopbackOutputTransport"), transport_(transport) {}

Awaitable<void> LoopbackOutputTransport::start(std::shared_ptr<StartFrame> frame) {
  co_await BaseOutputTransport::start(frame);
  co_await set_transport_ready(frame);
}

Awaitable<bool> LoopbackOutputTransport::write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) {
  transport_.record_audio(frame->audio);
  co_return true;
}

Awaitable<void> LoopbackOutputTransport::send_message(FramePtr frame) {
  if (auto* urgent = frame_cast<OutputTransportMessageUrgentFrame>(frame)) {
    transport_.record_message(urgent->message);
  } else if (auto* message = frame_cast<OutputTransportMessageFrame>(frame)) {
    transport_.record_message(message->message);
  }
  co_return;
}

LoopbackTransport::LoopbackTransport(std::optional<TransportParams> params)
    : BaseTransport(default_object_name("LoopbackTransport")) {
  auto p = params.value_or(default_params());
  input_ = std::make_shared<LoopbackInputTransport>(p, *this);
  output_ = std::make_shared<LoopbackOutputTransport>(p, *this);
  register_event_handler("on_client_connected");
  register_event_handler("on_client_disconnected");
}

Awaitable<void> LoopbackTransport::fire(const std::string& event) { co_await call_event_handler(event); }

Awaitable<void> LoopbackTransport::send_audio(std::string pcm, int sample_rate) {
  co_await input_->push_audio_frame(std::make_shared<InputAudioRawFrame>(std::move(pcm), sample_rate, 1));
}

Awaitable<void> LoopbackTransport::send_client_message(json::value message) {
  // Both ways: an RTVIProcessor ahead of the transport only gets the upstream copy.
  co_await input_->broadcast_frame_instance(std::make_shared<InputTransportMessageFrame>(std::move(message)));
}

Awaitable<void> LoopbackTransport::disconnect_client() { co_await fire("on_client_disconnected"); }

std::vector<json::object> LoopbackTransport::client_messages_of_type(const std::string& type) const {
  std::vector<json::object> out;
  for (auto& m : client_messages_) {
    if (!m.is_object()) continue;
    auto* t = m.as_object().if_contains("type");
    if (t && t->is_string() && t->as_string() == type) out.push_back(m.as_object());
  }
  return out;
}

}  // namespace pipecat
