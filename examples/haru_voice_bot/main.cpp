// A voice bot a browser talks to over WebRTC, with Haru-4B (a full-duplex speech-to-speech model) behind a
// websocket sidecar: browser -> Haru -> browser. Haru listens and talks at once, so there is no VAD, STT, LLM or TTS.
// Start the sidecar first: `uv run python haru_server.py` in haru-voice-demo. The browser cancels the echo.
//
// Environment, all optional: HARU_URL (default ws://127.0.0.1:8770), HARU_PRESET, HARU_LANG, HARU_VOICE,
// HARU_SPEAK_FIRST=1 (Haru opens the conversation), HARU_TEMPERATURE, and HARU_SESSION_FILE (a JSON file of
// session settings and character card, such as scenarios/lost_luggage.json; the variables above override it). The client is the web app in web/ (`npm run dev`,
// http://localhost:3700), whose prompt panel sets the card per session; HARU_* variables and the file are the defaults.
// Needs a build with -DPIPECAT_WITH_WEBRTC=ON.

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/services/haru/speech.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

/// Card and session settings a client may set in its start request. Haru's server checks the values again.
void apply_requested_settings(const std::shared_ptr<SmallWebRTCConnection>& connection, json::object& session) {
  const auto& data = connection->request_data();
  if (!data.is_object()) return;
  for (const char* key : {"preset", "persona", "name", "gender", "backchannel", "other_name", "relationship",
                          "situation", "lang", "voice", "speak_first", "temperature", "guidance", "eop_bias", "seed"}) {
    auto* v = data.as_object().if_contains(key);
    if (!v) continue;
    bool ok = v->is_bool() || v->is_number() || (v->is_string() && v->as_string().size() <= 4000);
    if (ok && !(v->is_string() && v->as_string().empty())) session[key] = *v;
  }
}

/// One client's session: its own transport, pipeline and runner, until the client leaves.
Awaitable<void> run_session(std::shared_ptr<SmallWebRTCConnection> connection) {
  TransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  auto transport = std::make_shared<SmallWebRTCTransport>(connection, params);

  HaruSpeechOptions options{.url = env("HARU_URL", "ws://127.0.0.1:8770")};
  if (auto path = env("HARU_SESSION_FILE"); !path.empty()) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot read HARU_SESSION_FILE " + path);
    std::stringstream text;
    text << file.rdbuf();
    options.session = json::parse(text.str()).as_object();
  }
  if (auto v = env("HARU_PRESET"); !v.empty()) options.session["preset"] = v;
  if (auto v = env("HARU_LANG"); !v.empty()) options.session["lang"] = v;
  if (auto v = env("HARU_VOICE"); !v.empty()) options.session["voice"] = v;
  if (auto v = env("HARU_TEMPERATURE"); !v.empty()) options.session["temperature"] = std::stod(v);
  if (auto v = env("HARU_SPEAK_FIRST"); !v.empty()) options.session["speak_first"] = v == "1";
  apply_requested_settings(connection, options.session);
  auto haru = std::make_shared<HaruSpeechService>(options);
  haru->add_event_handler("on_ready", [] { logger::info("Haru is listening"); });

  auto worker = std::make_shared<PipelineWorker>(
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{transport->input(), haru, transport->output()}),
      PipelineWorkerOptions{.params = {.enable_metrics = true}, .enable_rtvi = true});

  transport->add_event_handler("on_client_connected", [](std::string pc_id) -> Awaitable<void> {
    logger::info("Client connected: {}", pc_id);
    co_return;
  });
  transport->add_event_handler("on_client_disconnected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client {} disconnected", pc_id);
    co_await worker->cancel("client disconnected");
  });

  WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
  co_await runner.add_worker(worker);
  co_await runner.run();
}

Awaitable<void> serve() {
  auto ex = co_await asio::this_coro::executor;
  // No STUN server: the browser is on this machine.
  auto handler = std::make_shared<SmallWebRTCRequestHandler>(std::vector<IceServer>{});
  SmallWebRTCHttpServer server(
      handler,
      [ex](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
        asio::co_spawn(ex, run_session(std::move(connection)), asio::detached);
        co_return;
      },
      "127.0.0.1", 7860);  // localhost only: there is no authentication
  std::cout << "Waiting for a client on http://localhost:7860" << std::endl;
  co_await server.run();
}

}  // namespace

int main() {
  try {
    run_main(serve);
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
