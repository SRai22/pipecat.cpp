#include <boost/test/unit_test.hpp>

#include <cmath>
#include <cstring>
#include <numbers>

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/audio/utils.hpp"
#include "pipecat/serializers/protobuf.hpp"
#include "pipecat/serializers/twilio.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/transports/base_output.hpp"
#include "pipecat/transports/websocket/connection.hpp"
#include "pipecat/transports/websocket/server.hpp"
#include "pipecat/utils/string.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string sine(int rate, double freq, double secs, double amp = 0.5) {
  std::vector<float> s(static_cast<size_t>(rate * secs));
  for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<float>(amp * std::sin(2 * std::numbers::pi * freq * i / rate));
  return float_to_pcm16(s);
}

int zero_crossings(const std::string& pcm) {
  auto s = pcm16_to_float(pcm);
  int n = 0;
  for (size_t i = 1; i < s.size(); ++i) n += (s[i - 1] < 0) != (s[i] < 0);
  return n;
}

/// Records what it writes; takes about as long as the audio lasts.
class MockOutputTransport : public BaseOutputTransport {
 public:
  MockOutputTransport()
      : BaseOutputTransport(TransportParams{.audio_out_enabled = true, .audio_out_end_silence_secs = 0}, {},
                            "MockOutputTransport") {}
  size_t bytes_written = 0;
  Awaitable<void> start(std::shared_ptr<StartFrame> frame) override {
    co_await BaseOutputTransport::start(frame);
    co_await set_transport_ready(frame);
  }
  Awaitable<bool> write_audio_frame(std::shared_ptr<OutputAudioRawFrame> frame) override {
    bytes_written += frame->audio.size();
    co_await sleep(Seconds(0.001));
    co_return true;
  }
};

/// Turns input audio into output audio (an echo).
class EchoProcessor : public FrameProcessor {
 public:
  EchoProcessor() : FrameProcessor({}, "EchoProcessor") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* a = frame_cast<InputAudioRawFrame>(frame)) {
      co_await push_frame(std::make_shared<OutputAudioRawFrame>(a->audio, a->sample_rate, a->num_channels));
    } else {
      co_await push_frame(frame, direction);
    }
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(audio)

BOOST_AUTO_TEST_CASE(resampler_keeps_length_and_pitch) {
  auto in = sine(16000, 440, 1.0);
  auto out = resample_audio(in, 16000, 24000);
  BOOST_TEST(std::abs(static_cast<int>(out.size()) - 48000) <= 4);
  // 440Hz has 880 zero crossings per second at any rate.
  BOOST_TEST(std::abs(zero_crossings(out) - 880) <= 4);

  // Streamed in 20ms chunks gives the same amount of audio.
  StreamResampler r;
  std::string streamed;
  for (size_t off = 0; off < in.size(); off += 640) streamed += r.resample(std::string_view(in).substr(off, 640), 16000, 8000);
  streamed += r.flush();
  BOOST_TEST(std::abs(static_cast<int>(streamed.size()) - 16000) <= 64);
}

BOOST_AUTO_TEST_CASE(ulaw_round_trip) {
  auto pcm = sine(8000, 300, 0.1);
  auto back = ulaw_to_pcm16(pcm16_to_ulaw(pcm));
  auto a = pcm16_to_float(pcm), b = pcm16_to_float(back);
  double err = 0;
  for (size_t i = 0; i < a.size(); ++i) err = std::max(err, static_cast<double>(std::abs(a[i] - b[i])));
  BOOST_TEST(err < 0.02);
  auto alaw = alaw_to_pcm16(pcm16_to_alaw(pcm));
  BOOST_TEST(alaw.size() == pcm.size());
}

BOOST_AUTO_TEST_CASE(loudness_of_silence_and_tone) {
  BOOST_TEST(calculate_audio_volume(std::string(16000, '\0'), 16000) == 0.0);
  BOOST_TEST(calculate_audio_volume(sine(16000, 1000, 0.5), 16000) > 0.8);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(serializers)

BOOST_AUTO_TEST_CASE(protobuf_round_trip) {
  run_sync([]() -> Awaitable<void> {
    ProtobufFrameSerializer s;
    auto audio = std::make_shared<OutputAudioRawFrame>(std::string(320, 'x'), 16000, 1);
    auto data = co_await s.serialize(audio);
    BOOST_REQUIRE(data.has_value());
    auto back = co_await s.deserialize(*data);
    auto* in = frame_cast<InputAudioRawFrame>(back);
    BOOST_REQUIRE(in);
    BOOST_TEST(in->audio == audio->audio);
    BOOST_TEST(in->sample_rate == 16000);

    auto msg = std::make_shared<OutputTransportMessageFrame>(json::object{{"label", "rtvi-ai"}, {"type", "x"}});
    auto mdata = co_await s.serialize(msg);
    BOOST_REQUIRE(mdata.has_value());
    auto mback = co_await s.deserialize(*mdata);
    BOOST_TEST(frame_cast<InputTransportMessageFrame>(mback)->message.as_object().at("type").as_string() == "x");
  }());
}

BOOST_AUTO_TEST_CASE(twilio_media_and_clear) {
  run_sync([]() -> Awaitable<void> {
    TwilioFrameSerializer s({.stream_sid = "MZ1", .auto_hang_up = false});
    FrameProcessorSetup setup;
    setup.audio_in_sample_rate = 16000;
    co_await s.setup(setup);
    auto ulaw = pcm16_to_ulaw(sine(8000, 300, 0.02));
    json::object media{{"event", "media"}, {"media", json::object{{"payload", base64_encode(ulaw)}}}};
    auto frame = co_await s.deserialize({false, json::serialize(media)});
    auto* in = frame_cast<InputAudioRawFrame>(frame);
    BOOST_REQUIRE(in);
    BOOST_TEST(in->sample_rate == 16000);
    auto clear = co_await s.serialize(std::make_shared<InterruptionFrame>());
    BOOST_TEST(json::parse(clear->data).as_object().at("event").as_string() == "clear");
    auto dtmf = co_await s.deserialize({false, R"({"event":"dtmf","dtmf":{"digit":"5"}})"});
    BOOST_TEST((frame_cast<InputDTMFFrame>(dtmf)->button == KeypadEntry::FIVE));
  }());
}

BOOST_AUTO_TEST_CASE(twilio_interruption_resets_the_output_resampler) {
  run_sync([]() -> Awaitable<void> {
    TwilioFrameSerializer s({.stream_sid = "MZ1", .auto_hang_up = false});
    FrameProcessorSetup setup;
    setup.audio_in_sample_rate = 16000;
    co_await s.setup(setup);
    auto audio = [] { return std::make_shared<OutputAudioRawFrame>(sine(24000, 300, 0.03), 24000, 1); };
    auto first = co_await s.serialize(audio());
    co_await s.serialize(std::make_shared<InterruptionFrame>());
    // The end of the interrupted reply must not leak into the next: the same audio comes out the same.
    auto again = co_await s.serialize(audio());
    BOOST_REQUIRE(first && again);
    BOOST_TEST(again->data == first->data);
  }());
}

namespace {
struct RateSerializer : FrameSerializer {
  using FrameSerializer::FrameSerializer;
  Awaitable<std::optional<SerializedFrame>> serialize(FramePtr f) override {
    auto* a = frame_cast<AudioRawFrame>(f);
    co_return a ? std::optional<SerializedFrame>{{true, resample_audio_out(*a)}} : std::nullopt;
  }
  Awaitable<FramePtr> deserialize(const SerializedFrame& d) override {
    co_return std::make_shared<InputAudioRawFrame>(resample_audio_in(d.data), sample_rate_, 1);
  }
};
}  // namespace

BOOST_AUTO_TEST_CASE(base_serializer_converts_to_and_from_the_wire_rate) {
  run_sync([]() -> Awaitable<void> {
    RateSerializer s({.audio_in_sample_rate = 8000, .audio_out_sample_rate = 8000});
    FrameProcessorSetup setup;
    setup.audio_in_sample_rate = 16000;
    co_await s.setup(setup);
    auto out = co_await s.serialize(std::make_shared<OutputAudioRawFrame>(sine(24000, 300, 0.03), 24000, 1));
    BOOST_REQUIRE(out);
    BOOST_TEST(out->data.size() > 8000 * 2 * 0.025);  // ~30 ms at 8 kHz, 16-bit
    BOOST_TEST(out->data.size() < 8000 * 2 * 0.035);
    auto in = co_await s.deserialize({true, sine(8000, 300, 0.02)});
    BOOST_TEST(frame_cast<InputAudioRawFrame>(in)->audio.size() > 16000 * 2 * 0.015);
    // No wire rate: audio passes through unchanged.
    RateSerializer plain;
    co_await plain.setup(setup);
    auto raw = sine(24000, 300, 0.03);
    auto same = co_await plain.serialize(std::make_shared<OutputAudioRawFrame>(raw, 24000, 1));
    BOOST_TEST(same->data == raw);
  }());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(transports)

BOOST_AUTO_TEST_CASE(output_reports_bot_speaking_and_orders_text) {
  auto out = std::make_shared<MockOutputTransport>();
  auto text = std::make_shared<TTSTextFrame>("hi", TextType::SENTENCE);
  auto result = run_sync(run_test(
      out, {.frames_to_send = {std::make_shared<TTSStartedFrame>(),
                               std::make_shared<TTSAudioRawFrame>(std::string(24000 / 10 * 2, '\1'), 24000, 1), text,
                               std::make_shared<TTSStoppedFrame>(), std::make_shared<SleepFrame>(0.2)}}));
  BOOST_TEST(out->bytes_written >= 4800u);
  int started = 0, stopped = 0;
  size_t text_index = 0, last_audio = 0;
  for (size_t i = 0; i < result.down.size(); ++i) {
    started += is<BotStartedSpeakingFrame>(result.down[i]);
    stopped += is<BotStoppedSpeakingFrame>(result.down[i]);
    if (is<TTSAudioRawFrame>(result.down[i])) last_audio = i;
    if (result.down[i] == text) text_index = i;
  }
  BOOST_TEST(started == 1);
  BOOST_TEST(stopped == 1);
  BOOST_TEST(text_index > 0u);
  BOOST_TEST(last_audio > 0u);
}

BOOST_AUTO_TEST_CASE(websocket_server_echo) {
  run_sync([]() -> Awaitable<void> {
    auto serializer = std::make_shared<ProtobufFrameSerializer>();
    WebsocketServerParams params;
    params.audio_in_enabled = true;
    params.audio_out_enabled = true;
    params.audio_out_end_silence_secs = 0;
    params.serializer = serializer;
    auto transport = std::make_shared<WebsocketServerTransport>(params, "127.0.0.1", 18765);
    auto pipeline = std::make_shared<Pipeline>(
        std::vector<FrameProcessorPtr>{transport->input(), std::make_shared<EchoProcessor>(), transport->output()});
    auto worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
    WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
    co_await runner.add_worker(worker);

    size_t received_audio = 0;
    bool connected_event = false;
    transport->add_event_handler("on_client_connected", [&](std::string) { connected_event = true; });
    transport->add_event_handler("on_websocket_ready", [&]() -> Awaitable<void> {
      auto client = co_await WebsocketClient::connect("ws://127.0.0.1:18765/");
      auto audio = std::make_shared<OutputAudioRawFrame>(std::string(16000 / 100 * 2 * 4, '\2'), 16000, 1);
      auto data = co_await serializer->serialize(audio);
      for (int i = 0; i < 3; ++i) co_await client->send_binary(data->data);
      while (received_audio < 3 * 1280u) {
        auto msg = co_await wait_for(client->receive(), Seconds(2));
        auto frame = co_await serializer->deserialize({msg.binary, msg.data});
        if (auto* a = frame_cast<InputAudioRawFrame>(frame)) received_audio += a->audio.size();
      }
      co_await client->close();
      co_await worker->queue_frame(std::make_shared<EndFrame>());
    });
    co_await runner.run();
    BOOST_TEST(connected_event);
    BOOST_TEST(received_audio >= 3 * 1280u);
  }());
}

BOOST_AUTO_TEST_SUITE_END()


namespace {
/// Counts the audio reaching it and ends both workers once enough has arrived.
class AudioCounter : public FrameProcessor {
 public:
  AudioCounter(size_t wanted, std::function<Awaitable<void>()> done)
      : FrameProcessor({}, "AudioCounter"), wanted_(wanted), done_(std::move(done)) {}
  size_t received = 0;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* a = frame_cast<InputAudioRawFrame>(frame)) {
      received += a->audio.size();
      if (received >= wanted_ && !finished_) {
        finished_ = true;
        co_await done_();
      }
    }
    co_await push_frame(frame, direction);
  }

 private:
  size_t wanted_;
  std::function<Awaitable<void>()> done_;
  bool finished_ = false;
};
}  // namespace

BOOST_AUTO_TEST_SUITE(websocket_connection)

BOOST_AUTO_TEST_CASE(client_transport_talks_to_session_transport) {
  run_sync([]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    WebsocketServerParams params;
    params.audio_in_enabled = true;
    params.audio_out_enabled = true;
    params.audio_out_end_silence_secs = 0;
    params.serializer = std::make_shared<ProtobufFrameSerializer>();

    WorkerRunner runner(ex, {.handle_sigint = false});
    std::shared_ptr<PipelineWorker> client_worker, session_worker;
    auto end_both = [&]() -> Awaitable<void> {
      co_await client_worker->queue_frame(std::make_shared<EndFrame>());
      co_await session_worker->queue_frame(std::make_shared<EndFrame>());
    };

    // The host's own listener accepts, then hands the connection to a session transport.
    asio::ip::tcp::acceptor acceptor(ex, {asio::ip::make_address("127.0.0.1"), 18766});
    bool session_connected = false;
    asio::co_spawn(ex, [&]() -> Awaitable<void> {
      auto socket = co_await acceptor.async_accept(asio::use_awaitable);
      auto session = std::make_shared<WebsocketSessionTransport>(params, co_await WebsocketClient::accept(std::move(socket)));
      session->add_event_handler("on_client_connected", [&]() { session_connected = true; });
      session_worker = std::make_shared<PipelineWorker>(
          std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{session->input(), std::make_shared<EchoProcessor>(),
                                                                    session->output()}),
          PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
      co_await runner.add_worker(session_worker);
    }, asio::detached);

    auto client = std::make_shared<WebsocketClientTransport>(params, "ws://127.0.0.1:18766/");
    auto counter = std::make_shared<AudioCounter>(3 * 1280u, end_both);
    client_worker = std::make_shared<PipelineWorker>(
        std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{client->input(), counter, client->output()}),
        PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
    client->add_event_handler("on_connected", [&]() -> Awaitable<void> {
      for (int i = 0; i < 3; ++i)
        co_await client_worker->queue_frame(
            std::make_shared<OutputAudioRawFrame>(std::string(16000 / 100 * 2 * 4, ''), 16000, 1));
    });
    co_await runner.add_worker(client_worker);
    co_await wait_for(runner.run(), Seconds(10));
    BOOST_TEST(session_connected);
    BOOST_TEST(counter->received >= 3 * 1280u);
  }());
}

BOOST_AUTO_TEST_SUITE_END()

#ifdef PIPECAT_WITH_ONNXRUNTIME
#include "pipecat/audio/vad/silero.hpp"

BOOST_AUTO_TEST_SUITE(silero)

BOOST_AUTO_TEST_CASE(silence_is_not_speech) {
  SileroVADAnalyzer vad;
  vad.set_sample_rate(16000);
  std::string silence(512 * 2, '\0');
  float confidence = vad.voice_confidence(silence);
  BOOST_TEST(confidence < 0.1f);
  for (int i = 0; i < 20; ++i) BOOST_TEST((vad.analyze_audio(silence) == VADState::Quiet));
  BOOST_CHECK_THROW(vad.set_sample_rate(44100), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
#endif
