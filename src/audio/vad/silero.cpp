#include "pipecat/audio/vad/silero.hpp"

#include <array>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "pipecat/utils/logger.hpp"

#ifdef PIPECAT_WITH_ONNXRUNTIME
#include <onnxruntime_cxx_api.h>
#endif

#ifndef PIPECAT_DATA_DIR
#define PIPECAT_DATA_DIR "data"
#endif

namespace pipecat {

namespace {
// The model state is reset every couple of seconds of quiet audio, which
// keeps its recurrent state from drifting on long sessions.
constexpr double MODEL_RESET_INTERVAL_SECS = 2.0;
constexpr float MODEL_RESET_MAX_CONFIDENCE = 0.1f;
constexpr int MODEL_RESET_LOW_CONFIDENCE_WINDOWS = 5;
}  // namespace

std::string SileroVADAnalyzer::default_model_path() {
  if (const char* env = std::getenv("PIPECAT_SILERO_VAD_MODEL")) return env;
  return std::string(PIPECAT_DATA_DIR) + "/silero_vad.onnx";
}

#ifdef PIPECAT_WITH_ONNXRUNTIME

struct SileroVADAnalyzer::Model {
  Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "silero"};
  Ort::Session session{nullptr};
  std::array<float, 2 * 1 * 128> state{};
  std::vector<float> context;
  int last_sr = 0;

  explicit Model(const std::string& path) {
    Ort::SessionOptions opts;
    opts.SetIntraOpNumThreads(1);
    opts.SetInterOpNumThreads(1);
#ifdef _WIN32
    std::wstring wpath(path.begin(), path.end());
    session = Ort::Session(env, wpath.c_str(), opts);
#else
    session = Ort::Session(env, path.c_str(), opts);
#endif
  }

  void reset() {
    state.fill(0);
    context.clear();
    last_sr = 0;
  }

  float run(const std::vector<float>& samples, int sr) {
    size_t context_size = sr == 16000 ? 64 : 32;
    if (last_sr && last_sr != sr) reset();
    if (context.empty()) context.assign(context_size, 0.0f);
    std::vector<float> input(context);
    input.insert(input.end(), samples.begin(), samples.end());

    auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::array<int64_t, 2> input_shape{1, static_cast<int64_t>(input.size())};
    std::array<int64_t, 3> state_shape{2, 1, 128};
    int64_t sr_value = sr;
    std::array<Ort::Value, 3> inputs{
        Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), input_shape.data(), input_shape.size()),
        Ort::Value::CreateTensor<float>(mem, state.data(), state.size(), state_shape.data(), state_shape.size()),
        Ort::Value::CreateTensor<int64_t>(mem, &sr_value, 1, nullptr, 0)};
    const char* input_names[] = {"input", "state", "sr"};
    const char* output_names[] = {"output", "stateN"};
    auto outputs = session.Run(Ort::RunOptions{nullptr}, input_names, inputs.data(), inputs.size(), output_names, 2);
    float prob = outputs[0].GetTensorData<float>()[0];
    std::memcpy(state.data(), outputs[1].GetTensorData<float>(), state.size() * sizeof(float));
    context.assign(input.end() - static_cast<long>(context_size), input.end());
    last_sr = sr;
    return prob;
  }
};

SileroVADAnalyzer::SileroVADAnalyzer(std::optional<int> sample_rate, VADParams params,
                                     std::optional<std::string> model_path)
    : VADAnalyzer(sample_rate, params), model_(std::make_unique<Model>(model_path.value_or(default_model_path()))) {
  logger::debug("Loaded Silero VAD");
}

float SileroVADAnalyzer::voice_confidence(std::string_view buffer) {
  std::vector<float> samples(buffer.size() / 2);
  for (size_t i = 0; i < samples.size(); ++i) {
    int16_t s;
    std::memcpy(&s, buffer.data() + 2 * i, 2);
    samples[i] = s / 32768.0f;
  }
  try {
    float confidence = model_->run(samples, sample_rate_);
    maybe_reset_model(confidence);
    return confidence;
  } catch (const std::exception& e) {
    logger::error("Error analyzing audio with Silero VAD: {}", e.what());
    return 0.0f;
  }
}

void SileroVADAnalyzer::maybe_reset_model(float confidence) {
  ++windows_since_reset_;
  low_confidence_windows_ = confidence < MODEL_RESET_MAX_CONFIDENCE ? low_confidence_windows_ + 1 : 0;
  if (windows_since_reset_ * num_frames_required() >= MODEL_RESET_INTERVAL_SECS * sample_rate_ &&
      vad_state() == VADState::Quiet && low_confidence_windows_ >= MODEL_RESET_LOW_CONFIDENCE_WINDOWS) {
    model_->reset();
    windows_since_reset_ = 0;
  }
}

#else

struct SileroVADAnalyzer::Model {};

SileroVADAnalyzer::SileroVADAnalyzer(std::optional<int> sample_rate, VADParams params, std::optional<std::string>)
    : VADAnalyzer(sample_rate, params) {
  throw std::runtime_error("SileroVADAnalyzer needs pipecat built with PIPECAT_WITH_ONNXRUNTIME=ON");
}

float SileroVADAnalyzer::voice_confidence(std::string_view) { return 0.0f; }
void SileroVADAnalyzer::maybe_reset_model(float) {}

#endif

SileroVADAnalyzer::~SileroVADAnalyzer() = default;

void SileroVADAnalyzer::set_sample_rate(int sample_rate) {
  if (sample_rate != 16000 && sample_rate != 8000)
    throw std::invalid_argument("Silero VAD sample rate needs to be 16000 or 8000 (sample rate: " +
                                std::to_string(sample_rate) + ")");
  VADAnalyzer::set_sample_rate(sample_rate);
}

}  // namespace pipecat
