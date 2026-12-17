// A voice bot that can see: ask about what is in front of this computer's camera (or a looping video file) and it
// answers aloud. browser mic -> whisper.cpp (in this process) -> a vision model with the camera frame (llama-server) ->
// text to speech -> browser. The frames are also served as an MJPEG stream for the web UI,
// http://127.0.0.1:7861/stream.mjpg (and /snapshot.jpg), with the object detector's boxes as JSON at /detections.json
// for the page to draw. Each frame is encoded as JPEG once: the stream, the detector and the model all use that one.
//
// Environment: WHISPER_MODEL (a ggml-*.bin file) is required. Optional: VLM_BASE_URL, YOLO_URL (a /detect endpoint: its
// findings are shown on the stream and added to each question), CAMERA (an index, file or URL), CAMERA_FPS (frames per
// second taken from it, default 10), CAMERA_LOOP (0 plays a file once), STREAM_PORT (0 turns the stream off, default
// 7861), TTS_BASE_URL, TTS_MODEL, TTS_VOICE and BOT_PORT. README.md here starts the servers.
// With a detector, you can also say "tell me when someone walks in" and the bot speaks up when it happens (rules.hpp).
// Needs a build with -DPIPECAT_WITH_WEBRTC=ON -DPIPECAT_WITH_OPENCV=ON -DPIPECAT_WITH_WHISPER=ON.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <sstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

#include <boost/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include "pipecat/audio/vad/silero.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/audio/vad_processor.hpp"
#include "pipecat/processors/video/video_capture_processor.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/services/openai/tts.hpp"
#include "pipecat/services/whispercpp/stt.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/utils/image.hpp"
#include "pipecat/utils/image_cv.hpp"
#include "pipecat/utils/network.hpp"
#include "pipecat/workers/runner.hpp"
#include "rules.hpp"

#include "../request_settings.hpp"

using namespace pipecat;

namespace {

std::string env(const char* name, const char* fallback = "") {
  const char* v = std::getenv(name);
  return v ? v : fallback;
}

/// "2 persons (left, middle), 1 laptop (right)" from the detector's JSON reply; empty when it saw nothing.
std::string summarize_detections(const boost::json::value& reply) {
  const auto& o = reply.as_object();
  const double width = std::max(1.0, o.at("width").to_number<double>());
  static const char* const thirds[] = {"left", "middle", "right"};
  std::map<std::string, std::vector<std::string>> places;
  for (const auto& d : o.at("detections").as_array()) {
    const auto& det = d.as_object();
    const double centre = det.at("x").to_number<double>() + det.at("w").to_number<double>() / 2;
    places[std::string(det.at("label").as_string())].push_back(thirds[std::clamp(int(centre * 3 / width), 0, 2)]);
  }
  std::string out;
  for (const auto& [label, where] : places) {
    std::string name = label;
    std::replace(name.begin(), name.end(), '_', ' ');
    out += (out.empty() ? "" : ", ") + std::to_string(where.size()) + " " + name + (where.size() > 1 ? "s" : "") + " (";
    for (size_t i = 0; i < where.size(); ++i) out += (i ? ", " : "") + where[i];
    out += ")";
  }
  return out;
}

struct Box {
  std::string label;
  int x, y, w, h;
  double confidence;
};

using Jpeg = std::shared_ptr<const std::string>;

/// What the camera sees now, shared by the pipeline and the stream server: the newest frame as JPEG (shared, never
/// copied), and the detector's latest findings.
class Scene {
 public:
  void publish(Jpeg jpeg) {
    std::lock_guard lock(mutex_);
    jpeg_ = std::move(jpeg);
    ++seq_;
  }
  std::pair<Jpeg, uint64_t> latest() const {
    std::lock_guard lock(mutex_);
    return {jpeg_, seq_};
  }
  void set_detections(std::vector<Box> boxes, std::string summary, std::pair<int, int> frame_size) {
    vision_rules::Counts counts;
    for (const auto& b : boxes) {
      if (b.confidence < 0.5) continue;  // rules only act on clear detections
      std::string name = b.label;
      std::replace(name.begin(), name.end(), '_', ' ');
      ++counts[name];
    }
    rules.observe(counts, std::chrono::steady_clock::now());
    std::lock_guard lock(mutex_);
    boxes_ = std::move(boxes);
    frame_size_ = frame_size;
    summary_ = std::move(summary);
    detected_at_ = std::chrono::steady_clock::now();
  }
  /// "Tell me when someone walks in": spoken watch rules, fed by every detector reading.
  vision_rules::Engine rules;

  /// The boxes as JSON for the web UI to draw: positions are pixels of a `width` x `height` frame. Empty `boxes` when the
  /// detector has not answered lately.
  std::string detections_json() const {
    std::lock_guard lock(mutex_);
    boost::json::array boxes;
    if (fresh()) {
      for (const auto& b : boxes_)
        boxes.push_back({{"label", b.label}, {"x", b.x}, {"y", b.y}, {"w", b.w}, {"h", b.h}, {"confidence", b.confidence}});
    }
    return boost::json::serialize(
        boost::json::object{{"width", frame_size_.first}, {"height", frame_size_.second}, {"boxes", std::move(boxes)}});
  }
  /// The detector's findings, or nullopt when it has not answered lately (not configured, or down).
  std::optional<std::string> findings() const {
    std::lock_guard lock(mutex_);
    if (!fresh()) return std::nullopt;
    return summary_;
  }

 private:
  bool fresh() const {
    return detected_at_ && std::chrono::steady_clock::now() - *detected_at_ < std::chrono::seconds(3);
  }
  mutable std::mutex mutex_;
  Jpeg jpeg_;
  uint64_t seq_ = 0;
  std::vector<Box> boxes_;
  std::pair<int, int> frame_size_{0, 0};
  std::string summary_;
  std::optional<std::chrono::steady_clock::time_point> detected_at_;
};

/// Sends a frame's JPEG to the detector and stores what it found. (A free coroutine: GCC 13 crashes on a co_await inside
/// try in a member coroutine.) `busy` is cleared when it is done, so the caller keeps one request in flight.
Awaitable<void> detect_into(std::shared_ptr<Scene> scene, std::string url, Jpeg jpeg, std::pair<int, int> frame_size,
                            std::shared_ptr<std::atomic<bool>> busy) {
  Headers headers;
  headers.emplace_back("Content-Type", "image/jpeg");
  try {
    auto reply = co_await HttpClient::request("POST", std::move(url), std::move(headers), *jpeg, Seconds(5));
    auto parsed = boost::json::parse(reply.body);
    std::vector<Box> boxes;
    for (const auto& d : parsed.as_object().at("detections").as_array()) {
      const auto& det = d.as_object();
      boxes.push_back({std::string(det.at("label").as_string()), int(det.at("x").to_number<double>()),
                       int(det.at("y").to_number<double>()), int(det.at("w").to_number<double>()),
                       int(det.at("h").to_number<double>()), det.at("confidence").to_number<double>()});
    }
    scene->set_detections(std::move(boxes), summarize_detections(parsed), frame_size);
  } catch (const std::exception& e) {
    logger::warning("Object detector unavailable: {}", e.what());
  }
  *busy = false;
}

/// The frame as JPEG. Runs on a worker thread.
Jpeg encode_jpeg(const UserImageRawFrame& image) {
  std::vector<uchar> jpeg;
  cv::imencode(".jpg", image_view(image), jpeg, {cv::IMWRITE_JPEG_QUALITY, 75});
  return std::make_shared<const std::string>(jpeg.begin(), jpeg.end());
}

/// Encodes each frame as JPEG once and publishes it, then passes the frame on. With a detector, the newest JPEG is also
/// sent to it (one request at a time). The web UI draws the boxes; the frame itself is never drawn on.
class WatchFrames : public FrameProcessor {
 public:
  WatchFrames(std::shared_ptr<Scene> scene, std::string detector_url)
      : FrameProcessor({.keep_latest = droppable_video()}, "WatchFrames"),
        scene_(std::move(scene)),
        detector_url_(std::move(detector_url)),
        busy_(std::make_shared<std::atomic<bool>>(false)) {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    auto image = frame_ptr_cast<UserImageRawFrame>(frame);
    if (image && image->format == "BGR") {
      // Before the frame moves on, so a question that arrives with it finds this frame's JPEG.
      auto jpeg = co_await to_thread([image] { return encode_jpeg(*image); });
      scene_->publish(jpeg);
      if (!detector_url_.empty() && !busy_->exchange(true)) {
        auto ex = co_await asio::this_coro::executor;
        asio::co_spawn(ex, detect_into(scene_, detector_url_, std::move(jpeg), image->size, busy_), asio::detached);
      }
    }
    co_await push_frame(frame, direction);
  }

 private:
  std::shared_ptr<Scene> scene_;
  std::string detector_url_;
  std::shared_ptr<std::atomic<bool>> busy_;
};

/// Sends the model each question with the newest camera frame, and nothing from earlier turns: a small
/// vision model does better so, and old images would otherwise be resent every turn. The detector's findings
/// (from `scene`) are added when it is running.
///
/// It also carries the watch rules: a sentence like "tell me when someone walks in" sets one instead of reaching the
/// model, and every camera frame is a tick on which the bot says what a rule has found, once nobody is talking.
class AskAboutFrame : public FrameProcessor {
 public:
  AskAboutFrame(std::shared_ptr<Scene> scene, bool has_detector)
      : FrameProcessor({.keep_latest = droppable_video()}, "AskAboutFrame"), scene_(std::move(scene)), has_detector_(has_detector) {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    track_speech(frame);
    if (auto image = frame_ptr_cast<UserImageRawFrame>(frame)) {
      latest_ = image;  // kept here, not passed on
      co_await announce();
      co_return;
    }
    auto* turn = frame_cast<LLMContextFrame>(frame);
    if (!turn || direction != FrameDirection::Downstream) {
      co_await push_frame(frame, direction);
      co_return;
    }
    if (!latest_) {
      co_await push_frame(std::make_shared<TTSSpeakFrame>("I can't see the camera.", false));
      co_return;
    }
    auto question = standard_message_text(turn->context->messages().back().as_object());
    const auto rule = vision_rules::parse(question);
    if (rule.type != vision_rules::Parsed::Type::None) {
      co_await push_frame(std::make_shared<TTSSpeakFrame>(handle_rule(rule), false));
      co_return;
    }
    // The JPEG the stream is showing, not another encode of the frame; the frame itself only if there is none yet.
    auto jpeg = scene_->latest().first;
    if (!jpeg) {
      auto encoded = co_await to_thread([image = latest_] { return encode_image(image->image, image->size, image->format); });
      jpeg = std::make_shared<const std::string>(std::move(encoded.data));
    }
    std::string text = question;
    if (auto objects = scene_->findings())
      text = "Object detector findings: " + (objects->empty() ? "nothing detected" : *objects) + ".\nQuestion: " + question;
    auto context = std::make_shared<LLMContext>();
    context->add_message(LLMContext::create_image_message(*jpeg, "image/jpeg", text));
    logger::info("Asking about the camera: {}", text);
    co_await push_frame(std::make_shared<LLMContextFrame>(context));
  }

 private:
  using Time = std::optional<std::chrono::steady_clock::time_point>;

  /// Whether the user or the bot is talking, from the speaking frames that pass by (in either direction). A start
  /// with no stop is ignored after 30 s, so a missed frame cannot silence the rules for good.
  void track_speech(const FramePtr& frame) {
    const auto now = std::chrono::steady_clock::now();
    if (frame_cast<UserStartedSpeakingFrame>(frame)) user_since_ = now;
    if (frame_cast<UserStoppedSpeakingFrame>(frame)) user_since_.reset();
    if (frame_cast<BotStartedSpeakingFrame>(frame)) bot_since_ = now;
    if (frame_cast<BotStoppedSpeakingFrame>(frame)) bot_since_.reset();
  }

  static bool talking(const Time& since) {
    return since && std::chrono::steady_clock::now() - *since < std::chrono::seconds(30);
  }

  /// Says what the rules have found, unless someone is talking (it then waits; old news is dropped).
  Awaitable<void> announce() {
    if (talking(user_since_) || talking(bot_since_)) co_return;
    std::string text;
    for (const auto& line : scene_->rules.take_alerts(std::chrono::steady_clock::now())) text += (text.empty() ? "" : " ") + line;
    if (text.empty()) co_return;
    logger::info("Announcing: {}", text);
    co_await push_frame(std::make_shared<TTSSpeakFrame>(text, false));
  }

  /// Applies a spoken rule command and returns what to say back.
  std::string handle_rule(const vision_rules::Parsed& parsed) {
    using vision_rules::Parsed;
    size_t cleared = 0;
    if (parsed.type == Parsed::Type::Clear) cleared = scene_->rules.clear();
    if (parsed.type == Parsed::Type::Add) {
      if (!has_detector_) return "I need the object detector for that, and it isn't running.";
      if (!scene_->rules.add(parsed.rule)) return "I'm already watching for as many things as I can.";
      logger::info("Watching: {}", vision_rules::describe(parsed.rule));
    }
    return vision_rules::reply_for(parsed, cleared);
  }

  std::shared_ptr<Scene> scene_;
  bool has_detector_;
  std::shared_ptr<UserImageRawFrame> latest_;
  Time user_since_, bot_since_;
};

/// Writes `data` to the socket; the error, if any. (`data` is a parameter so that it lives as long as the write.)
Awaitable<boost::system::error_code> write_all(asio::ip::tcp::socket& socket, std::string data) {
  auto [ec, n] = co_await asio::async_write(socket, asio::buffer(data), asio::as_tuple(asio::use_awaitable));
  co_return ec;
}

/// Writes a header and then the JPEG, which is shared with the other clients and not copied.
Awaitable<boost::system::error_code> write_jpeg(asio::ip::tcp::socket& socket, std::string head, Jpeg jpeg,
                                                std::string tail = {}) {
  std::array<asio::const_buffer, 3> parts{asio::buffer(head), asio::buffer(*jpeg), asio::buffer(tail)};
  auto [ec, n] = co_await asio::async_write(socket, parts, asio::as_tuple(asio::use_awaitable));
  co_return ec;
}

/// One HTTP client of the stream server: GET /stream.mjpg (multipart, until the client leaves), /snapshot.jpg or
/// /detections.json (the detector's boxes, for the page to draw over the video).
Awaitable<void> stream_client(asio::ip::tcp::socket socket, std::shared_ptr<Scene> scene,
                              std::shared_ptr<std::atomic<int>> clients) {
  struct Count {  // at most 8 viewers at once
    std::shared_ptr<std::atomic<int>> n;
    ~Count() { --*n; }
  } count{clients};
  if (++*clients > 8) {
    co_await write_all(socket, "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    co_return;
  }
  asio::streambuf buf(8192);
  auto [read_ec, read_n] = co_await asio::async_read_until(socket, buf, "\r\n\r\n", asio::as_tuple(asio::use_awaitable));
  if (read_ec) co_return;
  std::istringstream request(std::string(asio::buffers_begin(buf.data()), asio::buffers_end(buf.data())));
  std::string method, path;
  request >> method >> path;
  const char* common = "Access-Control-Allow-Origin: *\r\nCache-Control: no-store\r\nConnection: close\r\n";
  if (method != "GET" || (path != "/stream.mjpg" && path != "/snapshot.jpg" && path != "/detections.json")) {
    co_await write_all(socket, std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n") + common + "\r\n");
    co_return;
  }
  if (path == "/detections.json") {
    auto json = scene->detections_json();
    co_await write_all(socket, std::string("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") +
                                   std::to_string(json.size()) + "\r\n" + common + "\r\n" + json);
    co_return;
  }
  if (path == "/snapshot.jpg") {
    auto [jpeg, seq] = scene->latest();
    if (!jpeg) {
      co_await write_all(socket, std::string("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n") + common + "\r\n");
    } else {
      co_await write_jpeg(socket,
                          std::string("HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: ") +
                              std::to_string(jpeg->size()) + "\r\n" + common + "\r\n",
                          jpeg);
    }
    co_return;
  }
  if (co_await write_all(socket, std::string("HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n") +
                                     common + "\r\n"))
    co_return;
  asio::steady_timer timer(co_await asio::this_coro::executor);
  uint64_t seen = 0;
  while (true) {
    auto [jpeg, seq] = scene->latest();
    if (seq != seen && jpeg) {
      seen = seq;
      if (co_await write_jpeg(socket,
                              "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + std::to_string(jpeg->size()) + "\r\n\r\n",
                              jpeg, "\r\n"))
        co_return;
    }
    timer.expires_after(std::chrono::milliseconds(30));
    co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
  }
}

/// Serves the stream on 127.0.0.1:`port` (loopback only: there is no authentication). A port in use is logged, not fatal.
Awaitable<void> serve_stream(std::shared_ptr<Scene> scene, unsigned short port) {
  auto ex = co_await asio::this_coro::executor;
  asio::ip::tcp::acceptor acceptor(ex);
  const asio::ip::tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), port);
  boost::system::error_code ec;
  acceptor.open(endpoint.protocol(), ec);
  acceptor.set_option(asio::socket_base::reuse_address(true), ec);
  acceptor.bind(endpoint, ec);
  if (!ec) acceptor.listen(asio::socket_base::max_listen_connections, ec);
  if (ec) {
    logger::warning("Camera stream not started on port {}: {}", port, ec.message());
    co_return;
  }
  logger::info("Camera stream on http://127.0.0.1:{}/stream.mjpg", port);
  auto clients = std::make_shared<std::atomic<int>>(0);
  while (true) {
    auto [accept_ec, socket] = co_await acceptor.async_accept(asio::as_tuple(asio::use_awaitable));
    if (accept_ec) co_return;
    asio::co_spawn(ex, stream_client(std::move(socket), scene, clients), asio::detached);
  }
}

/// One client's session: its own transport, pipeline and runner, until the client leaves.
Awaitable<void> run_session(std::shared_ptr<SmallWebRTCConnection> connection,
                            std::shared_ptr<WhisperCppModel> whisper, std::shared_ptr<Scene> scene) {
  TransportParams params;
  params.audio_in_enabled = true;
  params.audio_out_enabled = true;
  auto transport = std::make_shared<SmallWebRTCTransport>(connection, params);

  auto source = env("CAMERA", "0");
  VideoCaptureOptions camera_options{.source = source, .framerate = std::stoi(env("CAMERA_FPS", "10")), .loop = env("CAMERA_LOOP", "1") != "0"};
  if (source.find_first_not_of("0123456789") == std::string::npos) camera_options.source = std::stoi(source);
  auto camera = std::make_shared<VideoCaptureProcessor>(camera_options);

  // The segmented STT needs VAD frames from ahead of it.
  auto vad = std::make_shared<VADProcessor>(std::make_shared<SileroVADAnalyzer>());
  auto stt = std::make_shared<WhisperCppSTTService>(WhisperCppSTTOptions{.model = whisper});
  // llama-server serves the one model it was started with, whatever name is sent.
  auto llm = std::make_shared<OpenAILLMService>(OpenAILLMOptions{
      .base_url = env("VLM_BASE_URL", "http://localhost:8002/v1"),
      .model = "vlm",
      .llm = {.system_instruction = requested_system_prompt(
                  connection,
                  "You are a camera assistant that answers aloud. You are given the camera image and, sometimes, an object "
                  "detector's findings with each object's position. Trust the detector for what is present and how many; use "
                  "the image for colours, text, what people are doing and anything the detector does not list. Answer in one "
                  "to three short spoken sentences, with no lists or markdown.")}});
  auto tts = std::make_shared<OpenAITTSService>(OpenAITTSOptions{
      .base_url = env("TTS_BASE_URL", "http://localhost:8000/v3"),
      .model = env("TTS_MODEL", "OpenVINO/Kokoro-82M-int8-ov"),
      .voice = env("TTS_VOICE", "af_heart")});

  auto context = std::make_shared<LLMContext>();
  LLMContextAggregatorPair aggregators(context);

  auto worker = std::make_shared<PipelineWorker>(
      std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{
          transport->input(), camera, std::make_shared<WatchFrames>(scene, env("YOLO_URL")), vad, stt, aggregators.user(), std::make_shared<AskAboutFrame>(scene, !env("YOLO_URL").empty()), llm, tts,
          transport->output(), aggregators.assistant()}),
      PipelineWorkerOptions{.params = {.enable_metrics = true, .enable_usage_metrics = true}, .enable_rtvi = true});

  accept_system_prompt_changes(worker);
  transport->add_event_handler("on_client_connected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client connected: {}", pc_id);
    co_await worker->queue_frame(std::make_shared<TTSSpeakFrame>("Hello. Ask me what I can see.", false));
  });
  transport->add_event_handler("on_client_disconnected", [&](std::string pc_id) -> Awaitable<void> {
    logger::info("Client {} disconnected", pc_id);
    co_await worker->cancel("client disconnected");
  });

  WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
  co_await runner.add_worker(worker);
  co_await runner.run();
}

Awaitable<void> serve(std::shared_ptr<WhisperCppModel> whisper, unsigned short port, unsigned short stream_port) {
  auto ex = co_await asio::this_coro::executor;
  auto scene = std::make_shared<Scene>();
  if (stream_port) asio::co_spawn(ex, serve_stream(scene, stream_port), asio::detached);
  // No STUN server: the browser is on this machine.
  auto handler = std::make_shared<SmallWebRTCRequestHandler>(std::vector<IceServer>{});
  SmallWebRTCHttpServer server(
      handler,
      [ex, whisper, scene](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
        // The session runs on its own while the answer goes back to the client.
        asio::co_spawn(ex, run_session(std::move(connection), whisper, scene), asio::detached);
        co_return;
      },
      "127.0.0.1", port);  // localhost only: there is no authentication
  std::cout << "Waiting for a client on http://localhost:" << port << " (see README.md)" << std::endl;
  co_await server.run();
}

}  // namespace

int main() {
  try {
    auto path = env("WHISPER_MODEL");
    if (path.empty()) throw std::runtime_error("set WHISPER_MODEL to a ggml-*.bin file (see README.md)");
    auto whisper = WhisperCppModel::load(path, env("WHISPER_GPU", "0") == "1");
    auto port = static_cast<unsigned short>(std::stoi(env("BOT_PORT", "7860")));
    auto stream_port = static_cast<unsigned short>(std::stoi(env("STREAM_PORT", "7861")));
    run_main([&] { return serve(whisper, port, stream_port); });
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
