// Twilio Media Streams serializer.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/serializers/base_serializer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct TwilioFrameSerializerOptions {
  std::string stream_sid;
  std::optional<std::string> call_sid;
  std::optional<std::string> account_sid;
  std::optional<std::string> auth_token;
  int twilio_sample_rate = 8000;
  /// Overrides the pipeline's input sample rate.
  std::optional<int> sample_rate;
  /// Ends the call through Twilio's REST API on EndFrame / CancelFrame
  /// (needs call_sid, account_sid and auth_token).
  bool auto_hang_up = true;
};

/// Converts between pipeline audio and Twilio's 8kHz mu-law media messages.
class TwilioFrameSerializer : public FrameSerializer {
 public:
  explicit TwilioFrameSerializer(TwilioFrameSerializerOptions options);

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<std::optional<SerializedFrame>> serialize(FramePtr frame) override;
  Awaitable<FramePtr> deserialize(const SerializedFrame& data) override;

 private:
  Awaitable<void> hang_up_call();

  TwilioFrameSerializerOptions options_;
  int sample_rate_ = 16000;
  bool hangup_attempted_ = false;
  StreamResampler input_resampler_;
  StreamResampler output_resampler_;
};

}  // namespace pipecat
