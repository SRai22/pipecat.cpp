#include "pipecat/audio/turn/backchannel.hpp"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

#include "pipecat/utils/data.hpp"
#include "pipecat/utils/logger.hpp"

#ifdef PIPECAT_WITH_ONNXRUNTIME
#include <onnxruntime_cxx_api.h>
#endif

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

std::string BackchannelDetector::default_model_path() {
  if (const char* env = std::getenv("PIPECAT_BACKCHANNEL_MODEL")) return env;
  return data_file("backchannel-fp32.onnx");
}

#ifdef PIPECAT_WITH_ONNXRUNTIME

namespace {
// The streaming state, fed back from each "<name>_out" output (model.json: state_names).
struct StateSpec {
  const char* name;
  const char* out_name;
  std::vector<int64_t> shape;
};
const std::array<StateSpec, 7>& state_specs() {
  static const std::array<StateSpec, 7> specs{{{"audio_cache", "audio_cache_out", {1, 240}},
                                               {"stem_cache", "stem_cache_out", {1, 80, 4}},
                                               {"block0_cache", "block0_cache_out", {1, 128, 4}},
                                               {"block1_cache", "block1_cache_out", {1, 128, 8}},
                                               {"block2_cache", "block2_cache_out", {1, 128, 16}},
                                               {"block3_cache", "block3_cache_out", {1, 128, 32}},
                                               {"gru_state", "gru_state_out", {2, 1, 192}}}};
  return specs;
}
}  // namespace

struct BackchannelDetector::Model {
  Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "backchannel"};
  Ort::Session session{nullptr};
  std::array<std::vector<float>, 7> state;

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
    reset();
  }

  void reset() {
    for (size_t i = 0; i < state.size(); ++i) {
      int64_t size = 1;
      for (auto d : state_specs()[i].shape) size *= d;
      state[i].assign(static_cast<size_t>(size), 0.0f);
    }
  }
};

BackchannelDetector::BackchannelDetector(std::optional<std::string> model_path) {
  auto path = model_path.value_or(default_model_path());
  logger::debug("Loading backchannel detector from {}", path);
  model_ = std::make_unique<Model>(path);
}

BackchannelPrediction BackchannelDetector::predict(const std::vector<float>& chunk,
                                                   const std::array<BackchannelBotState, FRAMES_PER_CHUNK>& bot) {
  if (chunk.size() != CHUNK_SAMPLES) throw std::invalid_argument("BackchannelDetector takes 640 samples a call");

  // Per frame: speaking, the three times as fractions of 5 s, filler playing, 3 unused.
  std::array<float, FRAMES_PER_CHUNK * 8> bot_state{};
  for (int f = 0; f < FRAMES_PER_CHUNK; ++f) {
    auto scaled = [](double secs) { return static_cast<float>(std::clamp(secs, 0.0, 5.0) / 5.0); };
    float* v = bot_state.data() + f * 8;
    v[0] = bot[f].speaking ? 1.0f : 0.0f;
    v[1] = scaled(bot[f].since_onset);
    v[2] = scaled(bot[f].since_pause);
    v[3] = scaled(bot[f].since_stop);
  }

  auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  auto tensor = [&](float* data, size_t size, const std::vector<int64_t>& shape) {
    return Ort::Value::CreateTensor<float>(mem, data, size, shape.data(), shape.size());
  };
  std::vector<float> audio = chunk;
  std::vector<const char*> input_names{"chunk", "bot_state"};
  std::vector<const char*> output_names{"intent", "vad"};
  std::vector<Ort::Value> inputs;
  inputs.push_back(tensor(audio.data(), audio.size(), {1, CHUNK_SAMPLES}));
  inputs.push_back(tensor(bot_state.data(), bot_state.size(), {1, FRAMES_PER_CHUNK, 8}));
  for (size_t i = 0; i < model_->state.size(); ++i) {
    const auto& spec = state_specs()[i];
    input_names.push_back(spec.name);
    output_names.push_back(spec.out_name);
    inputs.push_back(tensor(model_->state[i].data(), model_->state[i].size(), spec.shape));
  }

  auto outputs = model_->session.Run(Ort::RunOptions{nullptr}, input_names.data(), inputs.data(), inputs.size(),
                                     output_names.data(), output_names.size());
  for (size_t i = 0; i < model_->state.size(); ++i) {
    const float* next = outputs[2 + i].GetTensorData<float>();
    std::copy_n(next, model_->state[i].size(), model_->state[i].begin());
  }
  // intent [1, 2, 5]: continuer, assessment, negative, floor_take, non_speech. The later frame is the newest.
  const float* intent = outputs[0].GetTensorData<float>() + (FRAMES_PER_CHUNK - 1) * 5;
  return {intent[0] + intent[1], intent[2] + intent[3], outputs[1].GetTensorData<float>()[FRAMES_PER_CHUNK - 1]};
}

void BackchannelDetector::reset() { model_->reset(); }

#else

struct BackchannelDetector::Model {};

BackchannelDetector::BackchannelDetector(std::optional<std::string>) {
  throw std::runtime_error("BackchannelDetector needs pipecat built with PIPECAT_WITH_ONNXRUNTIME=ON");
}

BackchannelPrediction BackchannelDetector::predict(const std::vector<float>&,
                                                   const std::array<BackchannelBotState, FRAMES_PER_CHUNK>&) {
  return {};
}

void BackchannelDetector::reset() {}

#endif

BackchannelDetector::~BackchannelDetector() = default;

}  // namespace pipecat
