#include "pipecat/serializers/twilio.hpp"

#include "pipecat/audio/utils.hpp"
#include "pipecat/utils/logger.hpp"
#include "pipecat/utils/network.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

TwilioFrameSerializer::TwilioFrameSerializer(TwilioFrameSerializerOptions options)
    : FrameSerializer({.ignore_rtvi_messages = true,
                      .audio_in_sample_rate = options.twilio_sample_rate,
                      .audio_out_sample_rate = options.twilio_sample_rate}), options_(std::move(options)) {
  if (options_.auto_hang_up && (!options_.call_sid || !options_.account_sid || !options_.auth_token)) {
    logger::warning("TwilioFrameSerializer: auto_hang_up needs call_sid, account_sid and auth_token; disabling it");
    options_.auto_hang_up = false;
  }
}

Awaitable<void> TwilioFrameSerializer::setup(const FrameProcessorSetup& setup) {
  co_await FrameSerializer::setup(setup);
  if (options_.sample_rate) sample_rate_ = *options_.sample_rate;
  co_return;
}

Awaitable<std::optional<SerializedFrame>> TwilioFrameSerializer::serialize(FramePtr frame) {
  if (options_.auto_hang_up && !hangup_attempted_ && is_any<EndFrame, CancelFrame>(frame)) {
    hangup_attempted_ = true;
    co_await hang_up_call();
    co_return std::nullopt;
  }
  if (is<InterruptionFrame>(frame)) {
    // The end of the interrupted reply must not leak into the next one.
    reset_audio_out();
    co_return SerializedFrame{false, json::serialize(json::object{{"event", "clear"}, {"streamSid", options_.stream_sid}})};
  }
  if (auto* a = frame_cast<AudioRawFrame>(frame)) {
    auto pcm = resample_audio_out(*a);
    if (pcm.empty()) co_return std::nullopt;
    json::object msg{{"event", "media"},
                     {"streamSid", options_.stream_sid},
                     {"media", json::object{{"payload", base64_encode(pcm16_to_ulaw(pcm))}}}};
    co_return SerializedFrame{false, json::serialize(msg)};
  }
  if (auto* m = frame_cast<OutputTransportMessageFrame>(frame)) {
    if (should_ignore_frame(frame)) co_return std::nullopt;
    co_return SerializedFrame{false, json::serialize(m->message)};
  }
  if (auto* u = frame_cast<OutputTransportMessageUrgentFrame>(frame)) {
    if (should_ignore_frame(frame)) co_return std::nullopt;
    co_return SerializedFrame{false, json::serialize(u->message)};
  }
  co_return std::nullopt;
}

Awaitable<FramePtr> TwilioFrameSerializer::deserialize(const SerializedFrame& data) {
  boost::system::error_code ec;
  auto v = json::parse(data.data, ec);
  if (ec || !v.is_object()) {
    logger::warning("Failed to parse JSON message: {}", data.data);
    co_return nullptr;
  }
  auto& msg = v.as_object();
  auto* event = msg.if_contains("event");
  if (!event || !event->is_string()) co_return nullptr;
  if (event->as_string() == "media") {
    auto* media = msg.if_contains("media");
    if (!media || !media->is_object()) co_return nullptr;
    auto* payload = media->as_object().if_contains("payload");
    if (!payload || !payload->is_string()) co_return nullptr;
    auto pcm = ulaw_to_pcm16(base64_decode(payload->as_string()));
    pcm = resample_audio_in(pcm);
    if (pcm.empty()) co_return nullptr;
    co_return std::make_shared<InputAudioRawFrame>(std::move(pcm), sample_rate_, 1);
  }
  if (event->as_string() == "dtmf") {
    auto* dtmf = msg.if_contains("dtmf");
    if (!dtmf || !dtmf->is_object()) co_return nullptr;
    auto* digit = dtmf->as_object().if_contains("digit");
    if (!digit || !digit->is_string() || digit->as_string().size() != 1) co_return nullptr;
    char d = digit->as_string()[0];
    if (std::string_view("0123456789#*").find(d) == std::string_view::npos) co_return nullptr;
    co_return std::make_shared<InputDTMFFrame>(static_cast<KeypadEntry>(d));
  }
  co_return nullptr;
}

Awaitable<void> TwilioFrameSerializer::hang_up_call() {
  auto url = "https://api.twilio.com/2010-04-01/Accounts/" + *options_.account_sid + "/Calls/" + *options_.call_sid +
             ".json";
  Headers headers{{"Authorization", "Basic " + base64_encode(*options_.account_sid + ":" + *options_.auth_token)},
                  {"Content-Type", "application/x-www-form-urlencoded"}};
  std::exception_ptr error;
  try {
    co_await HttpClient::request("POST", url, headers, "Status=completed");
    logger::info("Successfully terminated Twilio call {}", *options_.call_sid);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    if (extract_http_status_code(error) == 404) {
      logger::debug("Twilio call {} was already terminated", *options_.call_sid);
    } else {
      logger::error("Failed to hang up Twilio call: {}", exception_message(error));
    }
  }
}

}  // namespace pipecat
