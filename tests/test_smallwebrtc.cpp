// SmallWebRTC against a libdatachannel peer in the same process, which plays the browser.
#ifdef PIPECAT_WITH_WEBRTC

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <thread>

#include <rtc/rtc.hpp>
#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/transports/smallwebrtc/http_server.hpp"
#include "pipecat/transports/smallwebrtc/request_handler.hpp"
#include "pipecat/transports/smallwebrtc/transport.hpp"
#include "pipecat/utils/errors.hpp"
#include "pipecat/utils/network.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
using namespace std::chrono_literals;
namespace json = boost::json;

namespace {

/// What the Pipecat web client does: an audio and a video m-line, a data channel, Opus in both directions.
class FakeBrowser {
 public:
  FakeBrowser() {
    pc = std::make_shared<rtc::PeerConnection>(rtc::Configuration{});
    rtc::Description::Audio audio("audio", rtc::Description::Direction::SendRecv);
    audio.addOpusCodec(111);
    audio.addSSRC(1234, "browser-audio");
    track = pc->addTrack(audio);
    rtp = std::make_shared<rtc::RtpPacketizationConfig>(1234, "browser-audio", 111, 48000);
    auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(rtp);
    packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtp));
    packetizer->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
    track->setMediaHandler(packetizer);
    track->onMessage([this](rtc::binary packet) { on_rtp(packet); }, nullptr);

    rtc::Description::Video video("video", rtc::Description::Direction::SendRecv);
    video.addVP8Codec(96);
    video.addSSRC(5678, "browser-video");
    video_track = pc->addTrack(video);

    channel = pc->createDataChannel("pipecat");
    channel->onOpen([this] { channel_open = true; });
    channel->onMessage([](rtc::binary) {}, [this](std::string text) {
      std::lock_guard lock(mutex);
      texts.push_back(std::move(text));
    });
    pc->onStateChange([this](rtc::PeerConnection::State s) { state = s; });

    int err = 0;
    encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
    decoder = opus_decoder_create(48000, 1, &err);
  }

  ~FakeBrowser() {
    if (sender.joinable()) sender.join();
    pc->close();
    opus_encoder_destroy(encoder);
    opus_decoder_destroy(decoder);
  }

  /// The offer, with the candidates; made on the first call. It polls the gathering state instead of waiting
  /// for `onGatheringStateChange`: in about one run in seven that callback never came although the state was
  /// Complete and the description full (libdatachannel 0.24.6, seen only with this peer).
  const std::string& offer() {
    if (offer_.empty()) {
      pc->setLocalDescription();
      for (int i = 0; i < 1000 && pc->gatheringState() != rtc::PeerConnection::GatheringState::Complete; ++i) {
        std::this_thread::sleep_for(10ms);
      }
      BOOST_REQUIRE(pc->gatheringState() == rtc::PeerConnection::GatheringState::Complete);
      offer_ = std::string(*pc->localDescription());
    }
    return offer_;
  }

  void set_answer(const std::string& sdp) { pc->setRemoteDescription(rtc::Description(sdp, "answer")); }

  /// Sends a sine at `freq` in real time, from a thread of its own, once the track is open.
  void start_tone(double freq, double secs) {
    sender = std::thread([this, freq, secs] {
      for (int i = 0; i < 400 && !track->isOpen(); ++i) std::this_thread::sleep_for(50ms);
      std::vector<opus_int16> pcm(960);
      std::vector<unsigned char> out(1275);
      auto next = std::chrono::steady_clock::now();
      for (int frame = 0; frame < static_cast<int>(secs * 50); ++frame) {
        for (int s = 0; s < 960; ++s) {
          pcm[static_cast<size_t>(s)] = static_cast<opus_int16>(
              8000 * std::sin(2 * std::numbers::pi * freq * (frame * 960 + s) / 48000));
        }
        int n = opus_encode(encoder, pcm.data(), 960, out.data(), static_cast<opus_int32>(out.size()));
        rtp->timestamp += 960;
        if (track->isOpen() && n > 0) track->send(reinterpret_cast<const std::byte*>(out.data()), static_cast<size_t>(n));
        next += 20ms;
        std::this_thread::sleep_until(next);
      }
    });
  }

  size_t received_samples() {
    std::lock_guard lock(mutex);
    return received.size();
  }

  bool has_text(const std::string& needle) {
    std::lock_guard lock(mutex);
    for (auto& t : texts) {
      if (t.find(needle) != std::string::npos) return true;
    }
    return false;
  }

  /// The strongest sine amplitude near `freq` in the loudest 0.2 s of what arrived (Goertzel).
  double tone_power(double freq) {
    std::lock_guard lock(mutex);
    const size_t window = 9600;
    if (received.size() < window) return 0;
    double best = 0;
    for (size_t start = 0; start + window <= received.size(); start += 4800) {
      double w = 2 * std::numbers::pi * freq / 48000, coeff = 2 * std::cos(w), s1 = 0, s2 = 0;
      for (size_t i = 0; i < window; ++i) {
        double s0 = received[start + i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
      }
      best = std::max(best, std::sqrt(s1 * s1 + s2 * s2 - coeff * s1 * s2) / window);
    }
    return best;
  }

  std::shared_ptr<rtc::PeerConnection> pc;
  std::shared_ptr<rtc::Track> track, video_track;
  std::shared_ptr<rtc::DataChannel> channel;
  std::atomic<bool> channel_open{false};
  std::atomic<rtc::PeerConnection::State> state{rtc::PeerConnection::State::New};

 private:
  void on_rtp(const rtc::binary& packet) {
    if (packet.size() < 13) return;
    auto* p = reinterpret_cast<const unsigned char*>(packet.data());
    if (auto pt = p[1] & 0x7F; pt >= 64 && pt <= 95) return;  // RTCP
    std::vector<opus_int16> pcm(5760);
    int n = opus_decode(decoder, p + 12, static_cast<opus_int32>(packet.size() - 12), pcm.data(), 5760, 0);
    if (n <= 0) return;
    std::lock_guard lock(mutex);
    received.insert(received.end(), pcm.begin(), pcm.begin() + n);
  }

  std::mutex mutex;
  std::vector<std::string> texts;
  std::vector<opus_int16> received;
  std::string offer_;
  std::shared_ptr<rtc::RtpPacketizationConfig> rtp;
  OpusEncoder* encoder = nullptr;
  OpusDecoder* decoder = nullptr;
  std::thread sender;
};

/// Sends audio back, and answers a client message with `{"echo": <message>}`.
class EchoProcessor : public FrameProcessor {
 public:
  EchoProcessor() : FrameProcessor({}, "EchoProcessor") {}
  size_t messages = 0;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* a = frame_cast<InputAudioRawFrame>(frame)) {
      co_await push_frame(std::make_shared<OutputAudioRawFrame>(a->audio, a->sample_rate, a->num_channels));
    } else if (auto* m = frame_cast<InputTransportMessageFrame>(frame)) {
      if (direction == FrameDirection::Downstream) {
        ++messages;
        co_await push_frame(std::make_shared<OutputTransportMessageFrame>(json::object{{"echo", m->message}}));
      }
    } else {
      co_await push_frame(frame, direction);
    }
  }
};

SmallWebRTCRequest offer_request(FakeBrowser& browser) {
  SmallWebRTCRequest request;
  request.sdp = browser.offer();
  request.type = "offer";
  return request;
}

/// The HTTP status a patch request gets (200 when accepted). Plain functions rather than lambdas: GCC 13
/// stumbles over coroutine lambdas with braced temporaries in a co_await.
Awaitable<int> patch_status(SmallWebRTCRequestHandler& handler, std::string pc_id, std::vector<IceCandidate> candidates) {
  SmallWebRTCPatchRequest request;
  request.pc_id = std::move(pc_id);
  request.candidates = std::move(candidates);
  try {
    co_await handler.handle_patch_request(std::move(request));
  } catch (const SmallWebRTCRequestError& e) {
    co_return e.status;
  }
  co_return 200;
}

Awaitable<int> offer_status(SmallWebRTCRequestHandler& handler, FakeBrowser& browser, std::optional<std::string> pc_id) {
  auto request = offer_request(browser);
  request.pc_id = std::move(pc_id);
  try {
    co_await handler.handle_web_request(std::move(request), nullptr);
  } catch (const SmallWebRTCRequestError& e) {
    co_return e.status;
  }
  co_return 200;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(smallwebrtc)

BOOST_AUTO_TEST_CASE(requests_are_parsed_like_upstream) {
  auto r = SmallWebRTCRequest::from_json(
      json::parse(R"({"sdp":"x","type":"offer","pc_id":"p","restart_pc":true,"requestData":{"a":1}})"));
  BOOST_TEST(r.sdp == "x");
  BOOST_TEST(*r.pc_id == "p");
  BOOST_TEST(*r.restart_pc);
  BOOST_TEST(r.request_data.at("a").as_int64() == 1);
  BOOST_CHECK_THROW(SmallWebRTCRequest::from_json(json::parse(R"({"type":"offer"})")), std::invalid_argument);

  auto patch = SmallWebRTCPatchRequest::from_json(json::parse(
      R"({"pc_id":"p","candidates":[{"candidate":"candidate:1 1 UDP 1 1.2.3.4 5 typ host","sdp_mid":"0","sdp_mline_index":0},{"candidate":"","sdp_mid":"0","sdp_mline_index":0}]})"));
  BOOST_TEST(patch.candidates.size() == 2u);
  BOOST_TEST(patch.candidates[1].candidate.empty());
  BOOST_CHECK_THROW(SmallWebRTCPatchRequest::from_json(json::parse(R"({"pc_id":"p"})")), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(audio_and_messages_make_the_round_trip) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    FakeBrowser browser;
    SmallWebRTCRequestHandler handler;
    WorkerRunner runner(ex, {.handle_sigint = false});
    std::shared_ptr<PipelineWorker> worker;
    std::shared_ptr<SmallWebRTCTransport> transport;
    auto echo = std::make_shared<EchoProcessor>();
    bool connected_event = false;
    std::string app_message;
    std::shared_ptr<SmallWebRTCConnection> session;

    auto answer = co_await handler.handle_web_request(
        offer_request(browser), [&](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
          session = connection;
          TransportParams params;
          params.audio_in_enabled = true;
          params.audio_out_enabled = true;
          params.audio_out_end_silence_secs = 0;
          transport = std::make_shared<SmallWebRTCTransport>(connection, params);
          transport->add_event_handler("on_client_connected", [&](std::string) { connected_event = true; });
          transport->add_event_handler("on_app_message",
                                      [&](json::value m, std::string) { app_message = json::serialize(m); });
          auto pipeline = std::make_shared<Pipeline>(
              std::vector<FrameProcessorPtr>{transport->input(), echo, transport->output()});
          worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
          co_await runner.add_worker(worker);
        });
    BOOST_REQUIRE(worker);
    BOOST_TEST(answer.type == "answer");
    BOOST_TEST(answer.sdp.find("opus/48000/2") != std::string::npos);
    BOOST_TEST(answer.sdp.find("a=ssrc:") != std::string::npos);
    // The video m-line is refused, not accepted and dropped.
    BOOST_TEST(answer.sdp.find("m=video 0 ") != std::string::npos);
    browser.set_answer(answer.sdp);

    asio::co_spawn(ex, [&]() -> Awaitable<void> {
      co_await wait_until([&] { return browser.channel_open.load(); }, 15);
      browser.start_tone(440, 2.0);
      browser.channel->send(R"({"hello":"bot"})");
      // The client switches its camera off: a signalling message, which is not an app message.
      browser.channel->send(R"({"type":"signalling","message":{"type":"trackStatus","receiver_index":1,"enabled":false}})");
      co_await wait_until([&] { return browser.received_samples() > 48000 * 1.2 && browser.has_text("echo"); }, 15);
      co_await worker->queue_frame(std::make_shared<EndFrame>());
    }, asio::detached);
    co_await runner.run();

    BOOST_TEST(connected_event);
    BOOST_TEST(echo->messages == 1u);  // the trackStatus message did not reach the pipeline
    BOOST_TEST(!session->track_enabled(1));
    BOOST_TEST(session->track_enabled(0));
    BOOST_TEST(app_message == R"({"hello":"bot"})");
    BOOST_TEST(browser.has_text(R"("echo":{"hello":"bot"})"));
    // The tone came back through two resamplings and two Opus hops, still at 440 Hz and not at another pitch.
    BOOST_TEST(browser.received_samples() > 48000u);
    BOOST_TEST(browser.tone_power(440) > 20 * browser.tone_power(700));
    BOOST_TEST(browser.tone_power(440) > 100);
    // The bot says goodbye before it hangs up.
    for (int i = 0; i < 100 && !browser.has_text("peerLeft"); ++i) std::this_thread::sleep_for(20ms);
    BOOST_TEST(browser.has_text("peerLeft"));
  }());
}

BOOST_AUTO_TEST_CASE(a_new_offer_with_the_session_id_renegotiates_it) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    FakeBrowser browser;
    SmallWebRTCRequestHandler handler;
    WorkerRunner runner(ex, {.handle_sigint = false});
    std::shared_ptr<PipelineWorker> worker;
    std::shared_ptr<SmallWebRTCTransport> transport;

    auto answer = co_await handler.handle_web_request(
        offer_request(browser), [&](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
          TransportParams params;
          params.audio_in_enabled = true;
          params.audio_out_enabled = true;
          params.audio_out_end_silence_secs = 0;
          transport = std::make_shared<SmallWebRTCTransport>(connection, params);
          auto pipeline = std::make_shared<Pipeline>(
              std::vector<FrameProcessorPtr>{transport->input(), std::make_shared<EchoProcessor>(), transport->output()});
          worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
          co_await runner.add_worker(worker);
        });
    browser.set_answer(answer.sdp);

    std::string second_pc_id;
    asio::co_spawn(ex, [&]() -> Awaitable<void> {
      co_await wait_until([&] { return browser.channel_open.load(); }, 15);
      // The client offers again, naming the session.
      browser.pc->setLocalDescription(rtc::Description::Type::Offer);
      auto request = offer_request(browser);
      request.sdp = std::string(*browser.pc->localDescription());
      request.pc_id = answer.pc_id;
      auto renegotiated = co_await handler.handle_web_request(std::move(request), nullptr);
      second_pc_id = renegotiated.pc_id;
      browser.set_answer(renegotiated.sdp);
      // The session still works afterwards.
      browser.channel->send(R"({"after":"renegotiation"})");
      co_await wait_until([&] { return browser.has_text("renegotiation"); }, 15);
      co_await worker->queue_frame(std::make_shared<EndFrame>());
    }, asio::detached);
    co_await runner.run();

    BOOST_TEST(second_pc_id == answer.pc_id);
    BOOST_TEST(browser.has_text(R"("echo":{"after":"renegotiation"})"));
  }());
}

BOOST_AUTO_TEST_CASE(a_client_that_leaves_fires_on_client_disconnected) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    FakeBrowser browser;
    SmallWebRTCRequestHandler handler;
    WorkerRunner runner(ex, {.handle_sigint = false});
    std::shared_ptr<PipelineWorker> worker;
    std::shared_ptr<SmallWebRTCTransport> transport;
    bool connected = false, disconnected = false;

    auto answer = co_await handler.handle_web_request(
        offer_request(browser), [&](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
          TransportParams params;
          params.audio_in_enabled = true;
          params.audio_out_enabled = true;
          params.audio_out_end_silence_secs = 0;
          transport = std::make_shared<SmallWebRTCTransport>(connection, params);
          transport->add_event_handler("on_client_connected", [&](std::string) { connected = true; });
          transport->add_event_handler("on_client_disconnected", [&](std::string) { disconnected = true; });
          auto pipeline = std::make_shared<Pipeline>(
              std::vector<FrameProcessorPtr>{transport->input(), std::make_shared<EchoProcessor>(), transport->output()});
          worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
          co_await runner.add_worker(worker);
        });
    browser.set_answer(answer.sdp);

    asio::co_spawn(ex, [&]() -> Awaitable<void> {
      co_await wait_until([&] { return connected && browser.channel_open.load(); }, 15);
      browser.pc->close();
      co_await wait_until([&] { return disconnected; }, 40);
      co_await worker->queue_frame(std::make_shared<CancelFrame>());
    }, asio::detached);
    co_await runner.run();

    BOOST_TEST(connected);
    BOOST_TEST(disconnected);
  }());
}

BOOST_AUTO_TEST_CASE(single_mode_allows_one_connection_and_patches_find_it_by_id) {
  run_sync([]() -> Awaitable<void> {
    FakeBrowser first, second;
    std::vector<IceServer> no_servers;
    SmallWebRTCRequestHandler handler(no_servers, ConnectionMode::Single);
    auto answer = co_await handler.handle_web_request(offer_request(first), nullptr);

    // A second client without the id of the first, and one with another id: refused.
    const int r0 = co_await offer_status(handler, second, std::nullopt);
    BOOST_TEST(r0 == 400);
    const int r1 = co_await offer_status(handler, second, std::string("other"));
    BOOST_TEST(r1 == 400);

    // End-of-candidates is accepted; an unknown session is a 404.
    IceCandidate end_of_candidates;
    end_of_candidates.sdp_mid = "0";
    std::vector<IceCandidate> end_marker{end_of_candidates}, none;
    const int r2 = co_await patch_status(handler, answer.pc_id, end_marker);
    BOOST_TEST(r2 == 200);
    const int r3 = co_await patch_status(handler, std::string("nope"), none);
    BOOST_TEST(r3 == 404);
    co_await handler.close();
  }());
}

BOOST_AUTO_TEST_CASE(restarting_a_connection_gives_it_a_new_id) {
  run_sync([]() -> Awaitable<void> {
    FakeBrowser first, second;
    SmallWebRTCRequestHandler handler;
    auto answer = co_await handler.handle_web_request(offer_request(first), nullptr);
    auto request = offer_request(second);
    request.pc_id = answer.pc_id;
    request.restart_pc = true;
    std::vector<IceCandidate> none;
    auto restarted = co_await handler.handle_web_request(std::move(request), nullptr);
    BOOST_TEST(restarted.pc_id != answer.pc_id);
    BOOST_TEST(restarted.type == "answer");
    // The old id is gone, the new one is known.
    const int r4 = co_await patch_status(handler, answer.pc_id, none);
    BOOST_TEST(r4 == 404);
    const int r5 = co_await patch_status(handler, restarted.pc_id, none);
    BOOST_TEST(r5 == 200);
    co_await handler.close();
  }());
}

BOOST_AUTO_TEST_CASE(the_http_endpoints_connect_a_client) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    FakeBrowser browser;
    auto handler = std::make_shared<SmallWebRTCRequestHandler>();
    std::shared_ptr<SmallWebRTCConnection> connection;
    SmallWebRTCHttpServer server(handler, [&](std::shared_ptr<SmallWebRTCConnection> c) -> Awaitable<void> {
      connection = c;
      co_return;
    }, "127.0.0.1", 0);
    asio::cancellation_signal stop;
    bool server_done = false;
    asio::co_spawn(ex, server.run(), asio::bind_cancellation_slot(stop.slot(), [&](std::exception_ptr) { server_done = true; }));
    const bool r6 = co_await wait_until([&] { return server.port() != 0; });
    BOOST_REQUIRE(r6);
    auto base = "http://127.0.0.1:" + std::to_string(server.port());
    Headers json_headers{{"Content-Type", "application/json"}};

    auto body = json::serialize(json::object{{"sdp", browser.offer()}, {"type", "offer"}});
    auto response = co_await HttpClient::request("POST", base + "/sessions/abc/api/offer", json_headers, body);
    BOOST_TEST(response.status == 200);
    auto answer = json::parse(response.body).as_object();
    BOOST_TEST(answer.at("type").as_string() == "answer");
    BOOST_REQUIRE(connection);
    BOOST_TEST(std::string(answer.at("pc_id").as_string()) == connection->pc_id());
    browser.set_answer(std::string(answer.at("sdp").as_string()));
    const bool r7 = co_await wait_until([&] { return browser.state.load() == rtc::PeerConnection::State::Connected; }, 15);
    BOOST_TEST(r7);

    auto patch = json::serialize(json::object{
        {"pc_id", answer.at("pc_id")},
        {"candidates", json::array{json::object{{"candidate", ""}, {"sdp_mid", "0"}, {"sdp_mline_index", 0}}}}});
    const auto r8 = co_await HttpClient::request("PATCH", base + "/api/offer", json_headers, patch);
    BOOST_TEST(r8.status == 200);

    auto status_of = [&](std::string method, std::string path, std::string payload) -> Awaitable<int> {
      try {
        co_return (co_await HttpClient::request(method, base + path, json_headers, payload)).status;
      } catch (const HttpError& e) {
        co_return e.status();
      }
    };
    const int r9 = co_await status_of("POST", "/api/offer", "not json");
    BOOST_TEST(r9 == 422);
    const int r10 = co_await status_of("POST", "/api/offer", R"({"sdp":"x"})");
    BOOST_TEST(r10 == 422);
    const int r11 = co_await status_of("PATCH", "/api/offer", R"({"pc_id":"nope","candidates":[]})");
    BOOST_TEST(r11 == 404);
    const int r12 = co_await status_of("GET", "/nothing", "");
    BOOST_TEST(r12 == 404);
    const int r13 = co_await status_of("GET", "/status", "");
    BOOST_TEST(r13 == 200);
    const int r14 = co_await status_of("OPTIONS", "/api/offer", "");
    BOOST_TEST(r14 == 204);

    stop.emit(asio::cancellation_type::all);
    // The server's coroutine refers to `stop` and `server`: let it finish before they go.
    const bool stopped = co_await wait_until([&] { return server_done; });
    BOOST_TEST(stopped);
    co_await handler->close();
  }());
}

BOOST_AUTO_TEST_CASE(the_settings_a_client_sends_to_start_reach_its_connection) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    FakeBrowser browser;
    auto handler = std::make_shared<SmallWebRTCRequestHandler>();
    std::shared_ptr<SmallWebRTCConnection> connection;
    SmallWebRTCHttpServer server(handler, [&](std::shared_ptr<SmallWebRTCConnection> c) -> Awaitable<void> {
      connection = c;
      co_return;
    }, "127.0.0.1", 0);
    asio::cancellation_signal stop;
    bool server_done = false;
    asio::co_spawn(ex, server.run(), asio::bind_cancellation_slot(stop.slot(), [&](std::exception_ptr) { server_done = true; }));
    const bool listening = co_await wait_until([&] { return server.port() != 0; });
    BOOST_REQUIRE(listening);
    auto base = "http://127.0.0.1:" + std::to_string(server.port());
    Headers json_headers{{"Content-Type", "application/json"}};

    auto started = co_await HttpClient::request("POST", base + "/start", json_headers, R"({"system_prompt":"Be brief."})");
    BOOST_REQUIRE_EQUAL(started.status, 200);
    auto session = std::string(json::parse(started.body).as_object().at("sessionId").as_string());

    auto body = json::serialize(json::object{{"sdp", browser.offer()}, {"type", "offer"}});
    auto response = co_await HttpClient::request("POST", base + "/sessions/" + session + "/api/offer", json_headers, body);
    BOOST_TEST(response.status == 200);
    BOOST_REQUIRE(connection);
    BOOST_REQUIRE(connection->request_data().is_object());
    BOOST_TEST(connection->request_data().as_object().at("system_prompt").as_string() == "Be brief.");

    stop.emit(asio::cancellation_type::all);
    const bool stopped = co_await wait_until([&] { return server_done; });
    BOOST_TEST(stopped);
    co_await handler->close();
  }());
}

BOOST_AUTO_TEST_SUITE_END()

#endif  // PIPECAT_WITH_WEBRTC
