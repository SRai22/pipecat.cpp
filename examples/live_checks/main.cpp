// Checks the parts of pipecat.cpp that were only tested against mocks, against the real ElevenLabs,
// Gemini and OpenAI endpoints. Reads API keys from a .env file (argv[1], default ".env") or the
// environment: ELEVENLABS_API_KEY, GEMINI_API_KEY (or GOOGLE_API_KEY), OPENAI_API_KEY; optional
// ELEVENLABS_VOICE_ID, GEMINI_MODEL, OPENAI_MODEL. Keys are never printed. Each check prints one
// PASS/FAIL/SKIP line plus a few facts.

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>

#include "pipecat/services/elevenlabs/stt.hpp"
#include "pipecat/services/elevenlabs/tts.hpp"
#include "pipecat/services/google/llm.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::set<std::string> secrets;

void set_env(const std::string& key, const std::string& value) {
#ifdef _WIN32
  _putenv_s(key.c_str(), value.c_str());
#else
  setenv(key.c_str(), value.c_str(), 1);
#endif
}

void load_dotenv(const std::string& path) {
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = line.substr(0, eq), value = line.substr(eq + 1);
    while (!key.empty() && key.back() == ' ') key.pop_back();
    if (key.rfind("export ", 0) == 0) key = key.substr(7);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
      value = value.substr(1, value.size() - 2);
    if (value.empty() || std::getenv(key.c_str())) continue;
    set_env(key, value);
  }
}

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v && *v ? v : fallback;
}

/// Replaces any key value in `text`, in case a provider's error message echoes a credential.
std::string redact(std::string text) {
  for (auto& s : secrets)
    for (size_t p = text.find(s); !s.empty() && p != std::string::npos; p = text.find(s, p)) text.replace(p, s.size(), "<key>");
  return text.size() > 1500 ? text.substr(0, 1500) + "..." : text;
}

std::string key(const char* a, const char* b = nullptr) {
  std::string v = env(a);
  if (v.empty() && b) v = env(b);
  if (!v.empty()) secrets.insert(v);
  return v;
}

void report(const std::string& name, const std::string& verdict, const std::string& facts = "") {
  std::cout << verdict << "  " << name << (facts.empty() ? "" : "  -- " + redact(facts)) << "\n" << std::flush;
}

json::object weather_schema() {
  json::object city{{"type", "string"}};
  json::object temperature{{"type", "integer"}};
  json::object properties{{"city", city}, {"temperature_c", temperature}};
  return json::object{{"type", "object"},
                      {"properties", properties},
                      {"required", json::array{"city", "temperature_c"}},
                      {"additionalProperties", false}};
}

LLMContext weather_context() {
  LLMContext context;
  context.add_message(json::object{{"role", "user"}, {"content", "Paris is 21 degrees Celsius. Report the city and temperature."}});
  return context;
}

std::string facts_of(const StructuredInferenceResult& r) {
  std::ostringstream o;
  o << "text=" << r.text << " prompt=" << r.usage.prompt_tokens << " completion=" << r.usage.completion_tokens
    << " total=" << r.usage.total_tokens << " headers=" << r.headers.size();
  for (auto& [k, v] : r.headers)
    if (k.find("tier") != std::string::npos) o << " " << k << "=" << v;
  return o.str();
}

bool matches_schema(const json::value& v) {
  if (!v.is_object()) return false;
  auto& o = v.as_object();
  return o.contains("city") && o.at("city").is_string() && o.contains("temperature_c") && o.at("temperature_c").is_int64();
}

Awaitable<void> check_structured(const std::string& label, LLMService& service) {
  auto context = weather_context();
  try {
    InferenceOptions options;
    options.response_schema = weather_schema();
    options.response_schema_name = "weather";
    options.timeout_secs = 30;
    auto result = co_await service.run_structured_inference(context, options);
    bool ok = matches_schema(result.parsed) && result.usage.total_tokens > 0;
    report(label + " structured inference", ok ? "PASS" : "FAIL", facts_of(result));
  } catch (const std::exception& e) {
    report(label + " structured inference", "FAIL", e.what());
  }
}

std::string synthesized_text = "Hello there, this is a test of the speech pipeline.";

Awaitable<std::string> check_tts(const std::string& api_key, const std::string& voice) {
  std::string audio;
  try {
    ElevenLabsTTSOptions options;
    options.api_key = api_key;
    options.voice_id = voice;
    options.connect_on_start = false;
    options.voice_settings = json::object{{"stability", 0.5}, {"speed", 1.0}};
    auto tts = std::make_shared<ElevenLabsTTSService>(std::move(options));
    RunTestOptions run;
    run.frames_to_send = {std::make_shared<TTSSpeakFrame>(synthesized_text), std::make_shared<SleepFrame>(4.0)};
    run.pipeline_params.audio_out_sample_rate = 16000;
    auto result = co_await run_test(tts, std::move(run));
    size_t frames = 0, errors = 0, stopped = 0;
    std::string error_text;
    for (auto& f : result.down) {
      if (auto* a = frame_cast<TTSAudioRawFrame>(f)) {
        audio += a->audio;
        ++frames;
      }
      if (is<TTSStoppedFrame>(f)) ++stopped;
    }
    for (auto& f : result.up)
      if (auto* e = frame_cast<ErrorFrame>(f)) {
        ++errors;
        error_text = e->error;
      }
    bool ok = frames > 0 && audio.size() > 16000 && errors == 0 && stopped >= 1;
    report("ElevenLabs TTS (lazy connect, voice settings, 16 kHz)", ok ? "PASS" : "FAIL",
           "audio_frames=" + std::to_string(frames) + " bytes=" + std::to_string(audio.size()) +
               " stopped=" + std::to_string(stopped) + " errors=" + std::to_string(errors) + " " + error_text);
  } catch (const std::exception& e) {
    report("ElevenLabs TTS", "FAIL", e.what());
  }
  co_return audio;
}

Awaitable<void> check_stt(const std::string& api_key, const std::string& audio) {
  try {
    ElevenLabsSTTOptions options;
    options.api_key = api_key;
    auto stt = std::make_shared<ElevenLabsSTTService>(std::move(options));
    RunTestOptions run;
    run.frames_to_send.push_back(std::make_shared<VADUserStartedSpeakingFrame>(0.2));
    for (size_t i = 0; i < audio.size(); i += 3200)
      run.frames_to_send.push_back(std::make_shared<InputAudioRawFrame>(audio.substr(i, 3200), 16000, 1));
    run.frames_to_send.push_back(std::make_shared<VADUserStoppedSpeakingFrame>(0.2));
    run.frames_to_send.push_back(std::make_shared<SleepFrame>(6.0));
    auto result = co_await run_test(stt, std::move(run));
    std::string text, language, error_text;
    for (auto& f : result.down)
      if (auto* t = frame_cast<TranscriptionFrame>(f)) {
        text += t->text;
        language = t->language.value_or("");
      }
    for (auto& f : result.up)
      if (auto* e = frame_cast<ErrorFrame>(f)) error_text = e->error;
    std::string lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
    bool ok = lower.find("hello") != std::string::npos && lower.find("speech") != std::string::npos;
    report("ElevenLabs STT (HTTP, round trip of the TTS audio)", ok ? "PASS" : "FAIL",
           "text=\"" + text + "\" language=" + language + " " + error_text);
  } catch (const std::exception& e) {
    report("ElevenLabs STT", "FAIL", e.what());
  }
}

Awaitable<void> run_checks() {
  auto elevenlabs = key("ELEVENLABS_API_KEY");
  auto gemini = key("GEMINI_API_KEY", "GOOGLE_API_KEY");
  auto openai = key("OPENAI_API_KEY");

  if (gemini.empty()) {
    report("Gemini structured inference", "SKIP", "no GEMINI_API_KEY / GOOGLE_API_KEY");
  } else {
    GeminiLLMOptions options;
    options.api_key = gemini;
    options.model = env("GEMINI_MODEL", options.model.c_str());
    GeminiLLMService service(options);
    co_await check_structured("Gemini " + options.model, service);

    // A top-level `service_tier` request field (GEMINI_SERVICE_TIER, default flex, which may not answer in 30 s).
    GeminiLLMOptions tiered = options;
    tiered.settings = json::object{{"service_tier", env("GEMINI_SERVICE_TIER", "flex")}};
    GeminiLLMService tiered_service(tiered);
    co_await check_structured("Gemini with top-level service_tier", tiered_service);
  }

  if (openai.empty()) {
    report("OpenAI structured inference", "SKIP", "no OPENAI_API_KEY");
  } else {
    OpenAILLMOptions options;
    options.api_key = openai;
    options.model = env("OPENAI_MODEL", options.model.c_str());
    OpenAILLMService service(options);
    co_await check_structured("OpenAI " + options.model, service);
  }

  if (elevenlabs.empty()) {
    report("ElevenLabs TTS", "SKIP", "no ELEVENLABS_API_KEY");
    report("ElevenLabs STT", "SKIP", "no ELEVENLABS_API_KEY");
  } else {
    auto audio = co_await check_tts(elevenlabs, env("ELEVENLABS_VOICE_ID", "21m00Tcm4TlvDq8ikWAM"));
    if (audio.empty())
      report("ElevenLabs STT", "SKIP", "no audio from the TTS check");
    else
      co_await check_stt(elevenlabs, audio);
  }
}

}  // namespace

int main(int argc, char** argv) {
  load_dotenv(argc > 1 ? argv[1] : ".env");
  run_main([]() -> Awaitable<void> { co_await run_checks(); });
  return 0;
}
