// Base class for speech-to-text services.
#pragma once

#include <optional>
#include <string>

#include "pipecat/services/ai_service.hpp"

namespace pipecat {

struct STTServiceOptions {
  std::optional<std::string> name;
  /// Input rate; defaults to the pipeline's audio_in_sample_rate.
  std::optional<int> sample_rate;
  /// Pass input audio on downstream (the user aggregator runs VAD on it).
  bool audio_passthrough = true;
  /// Seconds from end of speech to final transcript, 99th percentile.
  double ttfs_p99_latency = 1.0;
  std::string user_id = "user";
};

/// Base class for STT services. Subclasses implement `run_stt()` to send
/// audio and push TranscriptionFrames / InterimTranscriptionFrames.
///
/// STT TTFB runs from the end of the user's speech (VAD stop) to the final
/// transcript. A service whose provider confirms finalization calls
/// `request_finalize()` when asking, and `confirm_finalize()` when told; the
/// next transcription is then marked `finalized`.
///
/// Events: on_connected(), on_disconnected(), on_connection_error(std::string)
class STTService : public AIService {
 public:
  STTService(boost::json::object settings, STTServiceOptions options, const char* type_name);

  int sample_rate() const { return sample_rate_; }
  bool is_muted() const { return muted_; }
  const std::string& user_id() const { return options_.user_id; }

  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;

  /// Sends audio to the provider.
  virtual Awaitable<void> run_stt(const std::string& audio) = 0;

 protected:
  bool is_own_settings_frame(const FramePtr& frame) const override { return is<STTUpdateSettingsFrame>(frame); }
  /// Called when VAD reports the user stopped speaking (e.g. to finalize).
  virtual Awaitable<void> on_user_stopped_speaking() { co_return; }
  virtual Awaitable<void> on_user_started_speaking() { co_return; }

  void request_finalize() { finalize_requested_ = true; }
  void confirm_finalize();

  /// Pushes a final transcription.
  Awaitable<void> push_transcription(const std::string& text, std::optional<std::string> language = std::nullopt,
                                     boost::json::value result = nullptr);
  Awaitable<void> push_interim_transcription(const std::string& text, std::optional<std::string> language = std::nullopt,
                                             boost::json::value result = nullptr);

  STTServiceOptions options_;
  int sample_rate_ = 0;

 private:
  Awaitable<void> ttfb_timeout_handler();

  bool muted_ = false;
  bool finalize_requested_ = false;
  bool finalize_pending_ = false;
  double audio_seconds_ = 0;
  Task ttfb_timeout_task_;
};

}  // namespace pipecat
