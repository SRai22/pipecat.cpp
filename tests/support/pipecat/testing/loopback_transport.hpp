// A transport for tests: the test plays the client, in memory.
#pragma once

#include <boost/json.hpp>

#include <memory>
#include <string>
#include <vector>

#include "pipecat/transports/base_input.hpp"
#include "pipecat/transports/base_output.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class LoopbackTransport;

class LoopbackInputTransport : public BaseInputTransport {
 public:
  LoopbackInputTransport(TransportParams params, LoopbackTransport& transport);
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;

 private:
  LoopbackTransport& transport_;
};

class LoopbackOutputTransport : public BaseOutputTransport {
 public:
  LoopbackOutputTransport(TransportParams params, LoopbackTransport& transport);
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) override;
  Awaitable<void> send_message(FramePtr frame) override;

 private:
  LoopbackTransport& transport_;
};

/// A transport whose "client" is the test. It follows the contract in `BaseTransport`'s comment:
/// client audio and messages go into the pipeline through `send_audio()` and `send_client_message()`,
/// and what the pipeline sends to the client is kept for the test to read. Audio is written without
/// pacing, so a test does not wait for playback.
///
/// Events: on_client_connected() when the pipeline starts, on_client_disconnected() after
/// `disconnect_client()`.
class LoopbackTransport : public BaseTransport {
 public:
  /// Audio in and out enabled, no end-of-session silence.
  explicit LoopbackTransport(std::optional<TransportParams> params = std::nullopt);

  std::shared_ptr<BaseInputTransport> input() override { return input_; }
  std::shared_ptr<BaseOutputTransport> output() override { return output_; }

  /// The client's microphone: 16-bit mono PCM.
  Awaitable<void> send_audio(std::string pcm, int sample_rate = 16000);
  /// A message from the client (for RTVI, an object with label "rtvi-ai").
  Awaitable<void> send_client_message(boost::json::value message);
  /// The client goes away.
  Awaitable<void> disconnect_client();

  /// What reached the client: audio the output transport played, and messages it sent.
  const std::vector<std::string>& played_audio() const { return played_audio_; }
  const std::vector<boost::json::value>& client_messages() const { return client_messages_; }
  /// The messages of one RTVI type ("server-message", "bot-ready"...).
  std::vector<boost::json::object> client_messages_of_type(const std::string& type) const;

  /// Used by the input and output sides.
  Awaitable<void> fire(const std::string& event);
  void record_audio(std::string pcm) { played_audio_.push_back(std::move(pcm)); }
  void record_message(boost::json::value message) { client_messages_.push_back(std::move(message)); }

 private:
  std::shared_ptr<LoopbackInputTransport> input_;
  std::shared_ptr<LoopbackOutputTransport> output_;
  std::vector<std::string> played_audio_;
  std::vector<boost::json::value> client_messages_;
};

}  // namespace pipecat
