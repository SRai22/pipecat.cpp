// STT service running whisper.cpp inside the process. Needs -DPIPECAT_WITH_WHISPER=ON.
#pragma once

#include <memory>
#include <string>

#include "pipecat/services/segmented_stt_service.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A whisper model's weights (a `ggml-*.bin` file), loaded once and shared by any number of services.
class WhisperCppModel {
 public:
  /// Loads the file, which blocks for as long as it takes to read it. Throws std::runtime_error.
  /// `use_gpu` only matters in a build whose ggml has a GPU backend.
  static std::shared_ptr<WhisperCppModel> load(const std::string& path, bool use_gpu = false);
  ~WhisperCppModel();

  struct Impl;
  Impl& impl() const { return *impl_; }

 private:
  explicit WhisperCppModel(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

struct WhisperCppSTTOptions {
  std::shared_ptr<WhisperCppModel> model;
  /// A language code, or empty to detect it (a multilingual model only).
  std::string language = "en";
  /// Words or spelling to expect.
  std::string prompt;
  /// CPU threads for transcription.
  int threads = 4;
  STTServiceOptions stt;
};

/// Transcribes each VAD-delimited segment with a model in this process, on a background thread.
/// Needs a VAD ahead of it, like every `SegmentedSTTService`.
/// The VAD is also what keeps silence away: given it, Whisper can make words up (often "you").
class WhisperCppSTTService : public SegmentedSTTService {
 public:
  explicit WhisperCppSTTService(WhisperCppSTTOptions options);
  ~WhisperCppSTTService() override;

  int segment_sample_rate() const override { return 16000; }
  bool wants_wav_segments() const override { return false; }
  Awaitable<void> run_segment(std::string audio) override;

 private:
  struct Session;
  WhisperCppSTTOptions whisper_;
  std::shared_ptr<Session> session_;
};

}  // namespace pipecat
