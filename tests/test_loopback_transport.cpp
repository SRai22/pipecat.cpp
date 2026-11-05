#include <boost/test/unit_test.hpp>

#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/audio/vad/vad_analyzer.hpp"
#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/audio/vad_processor.hpp"
#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/services/segmented_stt_service.hpp"
#include "pipecat/testing/loopback_transport.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::string pcm(int16_t value, int samples) {
  std::string out(static_cast<size_t>(samples) * 2, '\0');
  for (int i = 0; i < samples; ++i) std::memcpy(out.data() + 2 * i, &value, 2);
  return out;
}

/// Answers every speech segment with the same transcript.
class FixedTranscriptSTT : public SegmentedSTTService {
 public:
  FixedTranscriptSTT() : SegmentedSTTService(json::object{}, STTServiceOptions{}, "FixedTranscriptSTT") {}
  Awaitable<void> run_segment(std::string) override {
    co_await push_transcription("hello there", std::string("en"));
  }
};

/// Stands where the application logic would: records what reaches it, and answers a finished user
/// turn with a server message to the client and some audio.
class Probe : public FrameProcessor {
 public:
  Probe() : FrameProcessor({}, "Probe") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* m = frame_cast<RTVIClientMessageFrame>(frame)) {
      client_messages.push_back({m->type, m->data});
      if (m->type == "echo") {  // answer upstream, through every processor ahead of the probe
        auto reply = std::make_shared<RTVIServerMessageFrame>();
        reply->data = m->data;
        co_await push_frame(reply, FrameDirection::Upstream);
      }
    }
    if (is<LLMContextFrame>(frame)) {
      ++turns;
      auto server_message = std::make_shared<RTVIServerMessageFrame>();
      server_message->data = json::object{{"t", "speech"}, {"d", json::object{{"text", "ok"}}}};
      co_await push_frame(server_message);
      co_await push_frame(std::make_shared<OutputAudioRawFrame>(pcm(3000, 2400), 24000, 1));
      co_return;  // the context frame ends here: there is no LLM in this pipeline
    }
    co_await push_frame(frame, direction);
  }

  std::vector<std::pair<std::string, json::value>> client_messages;
  int turns = 0;
};

struct Session {
  std::shared_ptr<LoopbackTransport> transport = std::make_shared<LoopbackTransport>();
  std::shared_ptr<Probe> probe = std::make_shared<Probe>();
  int connects = 0;
  int disconnects = 0;
};

using Script = std::function<Awaitable<void>(Session&)>;

/// transport.input -> VAD -> segmented STT -> user aggregator -> probe -> transport.output, in a
/// worker that has RTVI enabled. Runs `script` once the pipeline has started, then ends the session.
Awaitable<std::shared_ptr<Session>> run_session(Script script) {
  auto session = std::make_shared<Session>();
  auto ex = co_await asio::this_coro::executor;

  VADParams vad_params{.confidence = 0.5f, .start_secs = 0.1f, .stop_secs = 0.1f, .min_volume = 0.0f};
  auto vad = std::make_shared<VADProcessor>(std::make_shared<EnergyVADAnalyzer>(std::nullopt, vad_params));
  auto context = std::make_shared<LLMContext>();
  LLMUserAggregatorParams aggregator_params;
  aggregator_params.user_turn_strategies.start = {std::make_shared<VADUserTurnStartStrategy>()};
  aggregator_params.user_turn_strategies.stop = {std::make_shared<SpeechTimeoutUserTurnStopStrategy>(0.1)};
  auto user = std::make_shared<LLMUserAggregator>(context, aggregator_params);

  std::vector<FrameProcessorPtr> processors;
  processors.push_back(session->transport->input());
  processors.push_back(vad);
  processors.push_back(std::make_shared<FixedTranscriptSTT>());
  processors.push_back(user);
  processors.push_back(session->probe);
  processors.push_back(session->transport->output());
  auto pipeline = std::make_shared<Pipeline>(processors);

  PipelineWorkerOptions options;
  options.enable_rtvi = true;
  options.idle_timeout_secs = std::nullopt;
  auto worker = std::make_shared<PipelineWorker>(pipeline, std::move(options));

  // Raw pointers: a handler holding a shared_ptr to its own owner would be a reference cycle.
  auto* s = session.get();
  auto* w = worker.get();
  session->transport->add_event_handler("on_client_connected", [s]() { ++s->connects; });
  session->transport->add_event_handler("on_client_disconnected", [s]() { ++s->disconnects; });
  worker->add_event_handler("on_pipeline_started", [s, w, script](FramePtr) -> Awaitable<void> {
    co_await script(*s);
    co_await w->queue_frame(std::make_shared<EndFrame>());
  });

  WorkerRunner runner(ex, {.handle_sigint = false});
  co_await runner.add_worker(worker);
  co_await runner.run();
  co_return session;
}

std::shared_ptr<Session> run(Script script) { return run_sync(run_session(std::move(script))); }

/// How many bytes of the probe's constant-3000 audio the client has been played.
size_t voiced_bytes(const LoopbackTransport& transport) {
  size_t voiced = 0;
  for (auto& chunk : transport.played_audio()) {
    for (size_t i = 0; i + 1 < chunk.size(); i += 2) {
      int16_t sample;
      std::memcpy(&sample, chunk.data() + i, 2);
      if (sample == 3000) voiced += 2;
    }
  }
  return voiced;
}

Awaitable<void> speak_then_pause(Session& s) {
  for (int i = 0; i < 10; ++i) co_await s.transport->send_audio(pcm(12000, 512));
  for (int i = 0; i < 10; ++i) co_await s.transport->send_audio(pcm(0, 512));
  co_await wait_until([&] {
    return s.probe->turns >= 1 && voiced_bytes(*s.transport) >= 4800u &&
           !s.transport->client_messages_of_type("server-message").empty();
  });
}

}  // namespace

BOOST_AUTO_TEST_SUITE(loopback_transport)

BOOST_AUTO_TEST_CASE(client_audio_runs_the_pipeline_and_the_reply_reaches_the_client) {
  auto s = run(speak_then_pause);
  BOOST_TEST(s->connects == 1);
  BOOST_TEST(s->probe->turns == 1);  // VAD -> segmented STT -> aggregator found one finished turn
  // The probe's audio (100 ms at 24 kHz is 4800 bytes of a constant 3000) was played; the transport
  // may add silence around it.
  BOOST_TEST(voiced_bytes(*s->transport) == 4800u);
}

BOOST_AUTO_TEST_CASE(a_server_message_pushed_by_a_processor_reaches_the_client) {
  auto s = run(speak_then_pause);
  auto messages = s->transport->client_messages_of_type("server-message");
  BOOST_REQUIRE_EQUAL(messages.size(), 1u);
  auto& data = messages[0].at("data").as_object();
  BOOST_TEST(data.at("t").as_string() == "speech");
  BOOST_TEST(data.at("d").as_object().at("text").as_string() == "ok");
  BOOST_TEST(messages[0].at("label").as_string() == "rtvi-ai");
}

BOOST_AUTO_TEST_CASE(a_client_message_reaches_a_downstream_processor_as_an_rtvi_client_message) {
  auto s = run([](Session& session) -> Awaitable<void> {
    co_await session.transport->send_client_message(rtvi::message(
        "client-message", json::object{{"t", "skip-wake"}, {"d", json::object{{"x", 1}}}}, "m1"));
    co_await wait_until([&] { return !session.probe->client_messages.empty(); });
  });
  BOOST_REQUIRE_EQUAL(s->probe->client_messages.size(), 1u);
  BOOST_TEST(s->probe->client_messages[0].first == "skip-wake");
  BOOST_TEST(s->probe->client_messages[0].second.as_object().at("x").as_int64() == 1);
}

BOOST_AUTO_TEST_CASE(a_server_message_pushed_upstream_is_sent_to_the_client_once) {
  auto s = run([](Session& session) -> Awaitable<void> {
    co_await session.transport->send_client_message(
        rtvi::message("client-message", json::object{{"t", "echo"}, {"d", json::object{{"x", 7}}}}, "m2"));
    co_await wait_until([&] { return !session.transport->client_messages_of_type("server-message").empty(); });
    co_await sleep(Seconds(0.1));  // a duplicate, if there were one, would follow at once
  });
  BOOST_TEST(s->transport->client_messages_of_type("server-message").size() == 1u);
}

BOOST_AUTO_TEST_CASE(client_ready_is_answered_with_bot_ready_through_the_transport) {
  auto s = run([](Session& session) -> Awaitable<void> {
    co_await session.transport->send_client_message(
        rtvi::message("client-ready", json::object{{"version", "2.0.0"}}, "abc"));
    co_await wait_until([&] { return !session.transport->client_messages_of_type("bot-ready").empty(); });
  });
  auto ready = s->transport->client_messages_of_type("bot-ready");
  BOOST_REQUIRE_EQUAL(ready.size(), 1u);
  BOOST_TEST(ready[0].at("id").as_string() == "abc");
}

BOOST_AUTO_TEST_CASE(the_disconnect_event_fires_when_the_client_goes) {
  auto s = run([](Session& session) -> Awaitable<void> {
    co_await session.transport->disconnect_client();
    co_await wait_until([&] { return session.disconnects == 1; });
  });
  BOOST_TEST(s->connects == 1);
  BOOST_TEST(s->disconnects == 1);
}

BOOST_AUTO_TEST_SUITE_END()
