// Base class for speech-to-text services.
#pragma once

#include <optional>
#include <string>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/services/ai_service.hpp"
#include "pipecat/turns/user_turn_strategies.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct STTServiceOptions {
  std::optional<std::string> name;
  /// Input rate; defaults to the pipeline's audio_in_sample_rate.
  std::optional<int> sample_rate;
  /// Pass input audio on downstream (the user aggregator runs VAD on it).
  bool audio_passthrough = true;
  /// Seconds from end of speech to final transcript, 99th percentile.
  double ttfs_p99_latency = 1.0;
  std::string user_id = "user";
  /// Answer a predicted end of turn ahead of the committed one (for services that
  /// predict one). Off by default: it spends an inference on every prediction,
  /// including the ones the service withdraws.
  bool enable_eager_end_of_turn = false;
  /// Whether the committed transcript is close enough to the predicted one to keep
  /// the speculative response; NormalizedMatch when unset.
  std::shared_ptr<EagerMatchPolicy> eager_match_policy;
};

/// Base class for STT services. Subclasses implement `run_stt()` to send
/// audio and push TranscriptionFrames / InterimTranscriptionFrames.
///
/// STT TTFB runs from the end of the user's speech (VAD stop) to the final
/// transcript. A service whose provider confirms finalization calls
/// `request_finalize()` when asking, and `confirm_finalize()` when told; the
/// next transcription is then marked `finalized`.
///
/// A service that predicts the end of a turn before committing to it reports it with
/// `push_eager_end_of_turn()`, withdraws it with `cancel_eager_end_of_turn()` when the
/// user resumes, and calls `clear_eager_end_of_turn()` when the turn commits. All three
/// are safe when no prediction is outstanding, and inert unless `enable_eager_end_of_turn`
/// is set. At most one prediction is outstanding at a time.
///
/// Events: on_connected(), on_disconnected(), on_connection_error(std::string)
class STTService : public AIService {
 public:
  STTService(boost::json::object settings, STTServiceOptions options, const char* type_name);

  int sample_rate() const { return sample_rate_; }
  /// The rate audio reaches `run_stt()` at: input audio at another rate is resampled to it. Defaults to
  /// `sample_rate()`.
  virtual int send_sample_rate() const { return sample_rate_; }
  bool is_muted() const { return muted_; }
  const std::string& user_id() const { return options_.user_id; }

  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;
  Awaitable<void> cleanup() override;

  /// Sends audio to the provider.
  virtual Awaitable<void> run_stt(const std::string& audio) = 0;

  bool eager_end_of_turn_pending() const { return eager_end_of_turn_pending_; }
  /// The turn strategies this service recommends: both leave turn detection to the
  /// service, and the eager ones also answer a predicted end of turn.
  UserTurnStrategies recommended_user_turn_strategies(bool enable_interruptions = true) const;

 protected:
  bool is_own_settings_frame(const FramePtr& frame) const override { return is<STTUpdateSettingsFrame>(frame); }
  /// Called when VAD reports the user stopped speaking (e.g. to finalize).
  virtual Awaitable<void> on_user_stopped_speaking() { co_return; }
  virtual Awaitable<void> on_user_started_speaking() { co_return; }

  /// Reports that the turn has probably ended.
  Awaitable<void> push_eager_end_of_turn(const std::string& transcript, std::optional<std::string> language = std::nullopt,
                                         boost::json::value result = nullptr);
  /// Withdraws the prediction.
  Awaitable<void> cancel_eager_end_of_turn();
  /// Resolves the prediction without withdrawing it: the committed transcript settles
  /// whatever was generated from it.
  void clear_eager_end_of_turn() { eager_end_of_turn_pending_ = false; }

  /// Stops waiting for a transcript after a speech stop (the p99 timer started when VAD reported
  /// the stop). A service that decides no transcript will follow calls this; otherwise the timer
  /// runs until the next transcript or until cleanup.
  Awaitable<void> cancel_ttfb_timeout();

  void request_finalize() { finalize_requested_ = true; }
  void confirm_finalize();
  /// Pushes a confirmed finalization that has no transcript to carry it: call it after `confirm_finalize()`
  /// when no text is left. Does nothing unless a confirmed finalization is waiting for a transcript.
  Awaitable<void> push_transcription_finalized();

  /// Pushes a final transcription. A service that diarizes passes the speaker from `speaker_for()`.
  Awaitable<void> push_transcription(const std::string& text, std::optional<std::string> language = std::nullopt,
                                     boost::json::value result = nullptr,
                                     std::optional<TranscriptionSpeaker> speaker = std::nullopt);
  Awaitable<void> push_interim_transcription(const std::string& text, std::optional<std::string> language = std::nullopt,
                                             boost::json::value result = nullptr,
                                             std::optional<TranscriptionSpeaker> speaker = std::nullopt);

  /// The speaker for a provider's diarization label: a label seen for the first time is numbered after the
  /// speakers before it, so numbers follow the order speakers first appeared in the session. Nullopt
  /// without a label.
  std::optional<TranscriptionSpeaker> speaker_for(const std::optional<std::string>& label);

  STTServiceOptions options_;
  int sample_rate_ = 0;

 private:
  Awaitable<void> ttfb_timeout_handler();

  bool muted_ = false;
  std::vector<TranscriptionSpeaker> speakers_;
  bool eager_end_of_turn_pending_ = false;
  bool finalize_requested_ = false;
  bool finalize_pending_ = false;
  double audio_seconds_ = 0;
  StreamResampler send_resampler_;
  Task ttfb_timeout_task_;
};

}  // namespace pipecat
