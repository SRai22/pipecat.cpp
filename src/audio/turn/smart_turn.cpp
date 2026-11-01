#include "pipecat/audio/turn/smart_turn.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <numbers>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/audio/utils.hpp"
#include "pipecat/clocks/clocks.hpp"
#include "pipecat/utils/logger.hpp"

#ifdef PIPECAT_WITH_ONNXRUNTIME
#include <onnxruntime_cxx_api.h>
#endif

#ifndef PIPECAT_DATA_DIR
#define PIPECAT_DATA_DIR "data"
#endif

namespace pipecat {

namespace {
double now_secs() { return monotonic_ns() / 1e9; }
}  // namespace

//
// BaseSmartTurn
//

BaseSmartTurn::BaseSmartTurn(std::optional<int> sample_rate, SmartTurnParams params)
    : BaseTurnAnalyzer(sample_rate), params_(params) {}

void BaseSmartTurn::reset(EndOfTurnState state) {
  // An incomplete verdict keeps the turn open.
  speech_triggered_ = state == EndOfTurnState::Incomplete;
  buffer_.clear();
  speech_start_time_ = 0;
  silence_ms_ = 0;
}

EndOfTurnState BaseSmartTurn::append_audio(std::string_view audio, bool is_speech) {
  auto* samples = reinterpret_cast<const int16_t*>(audio.data());
  size_t count = audio.size() / 2;
  double now = now_secs();
  buffer_.push_back({now, std::vector<int16_t>(samples, samples + count)});

  if (is_speech) {
    silence_ms_ = 0;
    speech_triggered_ = true;
    if (speech_start_time_ == 0) speech_start_time_ = now;
    return EndOfTurnState::Incomplete;
  }
  if (speech_triggered_) {
    silence_ms_ += static_cast<double>(count) / (sample_rate_ / 1000.0);
    if (silence_ms_ >= params_.stop_secs * 1000) {
      logger::debug("End of turn complete due to stop_secs. Silence in ms: {}", silence_ms_);
      reset(EndOfTurnState::Complete);
      return EndOfTurnState::Complete;
    }
  } else {
    // Before any speech the buffer only keeps the pre-speech window.
    double max_age = params_.pre_speech_ms / 1000 + params_.stop_secs + params_.max_duration_secs;
    auto keep = std::find_if(buffer_.begin(), buffer_.end(), [&](const Chunk& c) { return c.time >= now - max_age; });
    buffer_.erase(buffer_.begin(), keep);
  }
  return EndOfTurnState::Incomplete;
}

Awaitable<std::pair<EndOfTurnState, MetricsDataPtr>> BaseSmartTurn::analyze_end_of_turn() {
  // The model runs off the loop thread; it works on a copy of the audio.
  auto segment = co_await to_thread(
      [this, buffer = buffer_, start = speech_start_time_]() { return process_speech_segment(buffer, start); });
  if (segment.state == EndOfTurnState::Complete) reset(segment.state);
  logger::debug("End of turn result: {}", segment.state == EndOfTurnState::Complete ? "complete" : "incomplete");
  co_return std::make_pair(segment.state, segment.metrics);
}

BaseSmartTurn::Segment BaseSmartTurn::process_speech_segment(const std::vector<Chunk>& buffer,
                                                             double speech_start_time) {
  Segment out;
  if (buffer.empty()) return out;

  double start_time = speech_start_time - (params_.pre_speech_ms + vad_start_secs_ * 1000) / 1000;
  size_t start_index = 0;
  for (size_t i = 0; i < buffer.size(); ++i)
    if (buffer[i].time >= start_time) {
      start_index = i;
      break;
    }

  std::vector<float> audio;
  for (size_t i = start_index; i < buffer.size(); ++i)
    for (auto s : buffer[i].samples) audio.push_back(static_cast<float>(s) / 32768.0f);
  auto max_samples = static_cast<size_t>(params_.max_duration_secs * sample_rate_);
  if (audio.size() > max_samples) audio.erase(audio.begin(), audio.end() - max_samples);
  if (audio.empty()) return out;

  auto began = std::chrono::steady_clock::now();
  auto prediction = predict_endpoint(audio);
  auto metrics = std::make_shared<TurnMetricsData>();
  metrics->processor = "BaseSmartTurn";
  metrics->is_complete = prediction.complete;
  metrics->probability = prediction.probability;
  metrics->e2e_processing_time_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
  out.state = prediction.complete ? EndOfTurnState::Complete : EndOfTurnState::Incomplete;
  out.metrics = std::move(metrics);
  return out;
}

//
// Whisper-style log-mel features
//

namespace {

constexpr int N_FFT = 400;
constexpr int HOP = 160;
constexpr int N_MELS = 80;
constexpr int N_BINS = N_FFT / 2 + 1;
constexpr int MODEL_RATE = 16000;
constexpr int N_SAMPLES = MODEL_RATE * 8;
constexpr int N_FRAMES = N_SAMPLES / HOP;  // 800

using cd = std::complex<double>;

double hertz_to_mel(double f) {
  constexpr double min_log_hz = 1000.0, min_log_mel = 15.0;
  const double logstep = 27.0 / std::log(6.4);
  return f >= min_log_hz ? min_log_mel + std::log(f / min_log_hz) * logstep : 3.0 * f / 200.0;
}

double mel_to_hertz(double m) {
  constexpr double min_log_hz = 1000.0, min_log_mel = 15.0;
  const double logstep = std::log(6.4) / 27.0;
  return m >= min_log_mel ? min_log_hz * std::exp(logstep * (m - min_log_mel)) : 200.0 * m / 3.0;
}

/// Mixed-radix FFT for N_FFT (= 2^4 * 5^2), which isn't a power of two.
struct Fft {
  std::array<cd, N_FFT> tw;
  std::array<double, N_FFT> window;
  std::vector<double> mel_filters;  // [N_MELS][N_BINS]

  Fft() : mel_filters(static_cast<size_t>(N_MELS) * N_BINS) {
    for (int k = 0; k < N_FFT; ++k) {
      tw[k] = std::polar(1.0, -2 * std::numbers::pi * k / N_FFT);
      window[k] = 0.5 - 0.5 * std::cos(2 * std::numbers::pi * k / N_FFT);  // periodic Hann
    }
    // Slaney-normalized triangular filters.
    std::vector<double> filter_freqs(N_MELS + 2);
    double mel_max = hertz_to_mel(MODEL_RATE / 2.0);
    for (int i = 0; i < N_MELS + 2; ++i) filter_freqs[i] = mel_to_hertz(mel_max * i / (N_MELS + 1));
    for (int m = 0; m < N_MELS; ++m) {
      double enorm = 2.0 / (filter_freqs[m + 2] - filter_freqs[m]);
      for (int f = 0; f < N_BINS; ++f) {
        double hz = (MODEL_RATE / 2.0) * f / (N_BINS - 1);
        double down = -(filter_freqs[m] - hz) / (filter_freqs[m + 1] - filter_freqs[m]);
        double up = (filter_freqs[m + 2] - hz) / (filter_freqs[m + 2] - filter_freqs[m + 1]);
        mel_filters[static_cast<size_t>(m) * N_BINS + f] = std::max(0.0, std::min(down, up)) * enorm;
      }
    }
  }

  void run(const cd* in, cd* out, int n, int stride) const {
    if (n == 1) {
      out[0] = in[0];
      return;
    }
    int p = 2;
    while (n % p) ++p;
    int m = n / p;
    for (int q = 0; q < p; ++q) run(in + q * stride, out + q * m, m, stride * p);
    int step = N_FFT / n;
    std::array<cd, 8> tmp;
    for (int k = 0; k < m; ++k) {
      for (int q = 0; q < p; ++q) tmp[q] = out[q * m + k] * tw[(q * k * step) % N_FFT];
      for (int r = 0; r < p; ++r) {
        cd sum = 0;
        for (int q = 0; q < p; ++q) sum += tmp[q] * tw[(q * r * m * step) % N_FFT];
        out[r * m + k] = sum;
      }
    }
  }
};

const Fft& fft() {
  static const Fft instance;
  return instance;
}

}  // namespace

std::vector<float> compute_whisper_log_mel_features(const std::vector<float>& audio) {
  const auto& f = fft();
  std::vector<double> x(N_SAMPLES, 0.0);
  std::copy_n(audio.begin(), std::min<size_t>(audio.size(), N_SAMPLES), x.begin());

  // Zero-mean, unit-variance waveform before the spectrogram.
  double mean = 0, var = 0;
  for (double v : x) mean += v;
  mean /= N_SAMPLES;
  for (double v : x) var += (v - mean) * (v - mean);
  var /= N_SAMPLES;
  double inv_std = 1.0 / std::sqrt(var + 1e-7);
  for (double& v : x) v = (v - mean) * inv_std;

  // Reflect-padded by N_FFT/2 on both sides, so frames are centered.
  constexpr int pad = N_FFT / 2;
  auto sample = [&](int i) {
    if (i < 0) i = -i;
    if (i >= N_SAMPLES) i = 2 * (N_SAMPLES - 1) - i;
    return x[i];
  };

  std::vector<double> power(static_cast<size_t>(N_BINS) * N_FRAMES);
  std::array<cd, N_FFT> in, out;
  for (int t = 0; t < N_FRAMES; ++t) {
    for (int i = 0; i < N_FFT; ++i) in[i] = sample(t * HOP + i - pad) * f.window[i];
    f.run(in.data(), out.data(), N_FFT, 1);
    for (int k = 0; k < N_BINS; ++k) power[static_cast<size_t>(k) * N_FRAMES + t] = std::norm(out[k]);
  }

  std::vector<float> log_mel(static_cast<size_t>(N_MELS) * N_FRAMES);
  double max_log = -1e300;
  std::vector<double> logs(log_mel.size());
  for (int m = 0; m < N_MELS; ++m)
    for (int t = 0; t < N_FRAMES; ++t) {
      double sum = 0;
      for (int k = 0; k < N_BINS; ++k)
        sum += f.mel_filters[static_cast<size_t>(m) * N_BINS + k] * power[static_cast<size_t>(k) * N_FRAMES + t];
      double l = std::log10(std::max(1e-10, sum));
      logs[static_cast<size_t>(m) * N_FRAMES + t] = l;
      max_log = std::max(max_log, l);
    }
  for (size_t i = 0; i < logs.size(); ++i) log_mel[i] = static_cast<float>((std::max(logs[i], max_log - 8.0) + 4.0) / 4.0);
  return log_mel;
}

//
// Smart Turn v3
//

std::string LocalSmartTurnAnalyzerV3::default_model_path() {
  if (const char* env = std::getenv("PIPECAT_SMART_TURN_MODEL")) return env;
  return std::string(PIPECAT_DATA_DIR) + "/smart-turn-v3.2-cpu.onnx";
}

#ifdef PIPECAT_WITH_ONNXRUNTIME

struct LocalSmartTurnAnalyzerV3::Model {
  Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "smart_turn"};
  Ort::Session session{nullptr};

  Model(const std::string& path, int cpu_count) {
    Ort::SessionOptions opts;
    opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    opts.SetInterOpNumThreads(1);
    opts.SetIntraOpNumThreads(cpu_count);
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
#ifdef _WIN32
    std::wstring wpath(path.begin(), path.end());
    session = Ort::Session(env, wpath.c_str(), opts);
#else
    session = Ort::Session(env, path.c_str(), opts);
#endif
  }

  float run(std::vector<float>& features) {
    auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::array<int64_t, 3> shape{1, N_MELS, N_FRAMES};
    auto input = Ort::Value::CreateTensor<float>(mem, features.data(), features.size(), shape.data(), shape.size());
    const char* input_names[] = {"input_features"};
    const char* output_names[] = {"logits"};
    // The output name is read from the model rather than assumed.
    Ort::AllocatorWithDefaultOptions alloc;
    auto name = session.GetOutputNameAllocated(0, alloc);
    output_names[0] = name.get();
    auto outputs = session.Run(Ort::RunOptions{nullptr}, input_names, &input, 1, output_names, 1);
    return outputs[0].GetTensorData<float>()[0];
  }
};

LocalSmartTurnAnalyzerV3::LocalSmartTurnAnalyzerV3(std::optional<std::string> model_path, int cpu_count,
                                                   std::optional<int> sample_rate, SmartTurnParams params)
    : BaseSmartTurn(sample_rate, params) {
  auto path = model_path.value_or(default_model_path());
  logger::debug("Loading Smart Turn v3 model from {}", path);
  model_ = std::make_unique<Model>(path, cpu_count);
}

SmartTurnPrediction LocalSmartTurnAnalyzerV3::predict_endpoint(const std::vector<float>& audio) {
  std::vector<float> samples = audio;
  int rate = sample_rate_ ? sample_rate_ : MODEL_RATE;
  if (rate != MODEL_RATE) samples = pcm16_to_float(resample_audio(float_to_pcm16(samples), rate, MODEL_RATE));
  // The model sees the last 8 seconds, padded with leading zeros when shorter.
  if (samples.size() > N_SAMPLES) {
    samples.erase(samples.begin(), samples.end() - N_SAMPLES);
  } else if (samples.size() < N_SAMPLES) {
    samples.insert(samples.begin(), N_SAMPLES - samples.size(), 0.0f);
  }
  auto features = compute_whisper_log_mel_features(samples);
  float probability = model_->run(features);
  return {probability > 0.5f, probability};
}

#else

struct LocalSmartTurnAnalyzerV3::Model {};

LocalSmartTurnAnalyzerV3::LocalSmartTurnAnalyzerV3(std::optional<std::string>, int, std::optional<int> sample_rate,
                                                   SmartTurnParams params)
    : BaseSmartTurn(sample_rate, params) {
  throw std::runtime_error("LocalSmartTurnAnalyzerV3 needs a build with PIPECAT_WITH_ONNXRUNTIME");
}

SmartTurnPrediction LocalSmartTurnAnalyzerV3::predict_endpoint(const std::vector<float>&) { return {}; }

#endif

LocalSmartTurnAnalyzerV3::~LocalSmartTurnAnalyzerV3() = default;

}  // namespace pipecat
