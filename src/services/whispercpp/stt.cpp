#include "pipecat/services/whispercpp/stt.hpp"

#include <cstring>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "whisper.h"

#include "../ggml/log.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

struct WhisperCppModel::Impl {
  whisper_context* context = nullptr;
  ~Impl() {
    if (context) whisper_free(context);
  }
};

WhisperCppModel::WhisperCppModel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WhisperCppModel::~WhisperCppModel() = default;

std::shared_ptr<WhisperCppModel> WhisperCppModel::load(const std::string& path, bool use_gpu) {
  static std::once_flag once;
  std::call_once(once, [] { whisper_log_set(ggml_log_to_pipecat, nullptr); });
  auto impl = std::make_unique<Impl>();
  auto params = whisper_context_default_params();
  params.use_gpu = use_gpu;
  impl->context = whisper_init_from_file_with_params_no_state(path.c_str(), params);
  if (!impl->context) throw std::runtime_error("whisper.cpp could not load the model " + path);
  return std::shared_ptr<WhisperCppModel>(new WhisperCppModel(std::move(impl)));
}

/// This service's decoding state; the background thread keeps it and the model alive.
struct WhisperCppSTTService::Session {
  std::shared_ptr<WhisperCppModel> model;
  std::mutex mutex;
  whisper_state* state = nullptr;
  ~Session() {
    if (state) whisper_free_state(state);
  }
};

WhisperCppSTTService::WhisperCppSTTService(WhisperCppSTTOptions options)
    : SegmentedSTTService(json::object{{"language", options.language}, {"prompt", options.prompt}}, options.stt,
                          "WhisperCppSTTService"),
      whisper_(std::move(options)),
      session_(std::make_shared<Session>()) {
  if (!whisper_.model) throw std::invalid_argument("WhisperCppSTTService needs a model");
  session_->model = whisper_.model;
  session_->state = whisper_init_state(whisper_.model->impl().context);
  if (!session_->state) throw std::runtime_error("whisper.cpp could not create its state");
}

WhisperCppSTTService::~WhisperCppSTTService() = default;

Awaitable<void> WhisperCppSTTService::run_segment(std::string audio) {
  std::vector<float> samples(audio.size() / sizeof(int16_t));
  for (size_t i = 0; i < samples.size(); ++i) {
    int16_t sample;
    std::memcpy(&sample, audio.data() + i * sizeof sample, sizeof sample);
    samples[i] = sample / 32768.0f;
  }
  auto language = setting_string("language");
  auto transcribe = [session = session_, samples = std::move(samples), language, prompt = setting_string("prompt"),
                     threads = whisper_.threads] {
    std::lock_guard lock(session->mutex);
    auto params = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    params.n_threads = threads;
    params.language = language.empty() ? "auto" : language.c_str();
    params.initial_prompt = prompt.empty() ? nullptr : prompt.c_str();
    params.print_progress = false;
    params.print_realtime = false;
    params.print_timestamps = false;
    params.no_timestamps = true;
    params.no_context = true;
    params.suppress_nst = true;
    if (whisper_full_with_state(session->model->impl().context, session->state, params, samples.data(),
                                static_cast<int>(samples.size())) != 0)
      throw std::runtime_error("whisper.cpp could not transcribe");
    std::string said;
    for (int i = 0; i < whisper_full_n_segments_from_state(session->state); ++i)
      said += whisper_full_get_segment_text_from_state(session->state, i);
    return said;
  };

  co_await start_processing_metrics();
  std::string said = co_await to_thread(std::move(transcribe));
  auto first = said.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) co_return;
  said = said.substr(first, said.find_last_not_of(" \t\r\n") - first + 1);
  // Whisper's notes on silence or noise, such as "[BLANK_AUDIO]", are not speech.
  if (said.front() == '[' && said.back() == ']') co_return;
  co_await stop_processing_metrics();
  logger::debug("{}: transcription [{}]", name(), said);
  co_await push_transcription(said, language.empty() ? std::nullopt : std::optional(language));
}

}  // namespace pipecat
