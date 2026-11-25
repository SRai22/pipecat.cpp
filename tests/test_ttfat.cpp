// Time to first answer token (TTFAT): the metric in the processor metrics and in LLM services.
#include <boost/test/unit_test.hpp>

#include "pipecat/processors/metrics/frame_processor_metrics.hpp"
#include "pipecat/services/llm_service.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/testing/mock_http_server.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Starts and stops TTFB, thinks for 0.1 s, then answers with text, or with a function call when `call` is set.
class ThinkingLLM : public LLMService {
 public:
  ThinkingLLM(bool call, bool realtime)
      : LLMService(json::object{{"model", "mock"}}, {}, std::make_unique<OpenAILLMAdapter>(), "ThinkingLLM"),
        call_(call),
        realtime_(realtime) {}

  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override {
    auto f = std::make_shared<LLMServiceMetadataFrame>();
    f->service_name = name();
    f->is_realtime_service = realtime_;
    return f;
  }

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    co_await start_ttfb_metrics();
    co_await sleep(Seconds(0.05));
    co_await stop_ttfb_metrics();
    co_await sleep(Seconds(0.1));  // reasoning, before the answer
    if (call_) {
      if (!realtime_) co_await stop_ttfat_metrics();
      // Built first, here and in other tests: GCC 13 crashes on a braced list passed to a coroutine.
      std::vector<FunctionCallFromLLM> calls;
      calls.push_back({"get_weather", "call_1", json::object{}, context});
      co_await run_function_calls(std::move(calls));
    } else {
      co_await push_llm_text("Hi ");
      co_await push_llm_text("there.");
    }
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }

 private:
  bool call_;
  bool realtime_;
};

std::vector<TTFATMetricsData> run_llm(bool call, bool realtime) {
  auto context = std::make_shared<LLMContext>(
      json::array{json::object{{"role", "user"}, {"content", "hello"}}});
  PipelineParams params;
  params.enable_metrics = true;
  auto result = run_sync(run_test(std::make_shared<ThinkingLLM>(call, realtime),
                                  {.frames_to_send = {std::make_shared<LLMContextFrame>(context),
                                                      std::make_shared<SleepFrame>(0.5)},
                                   .pipeline_params = params}));
  std::vector<TTFATMetricsData> found;
  for (auto& f : result.down)
    if (auto* m = frame_cast<MetricsFrame>(f))
      for (auto& d : m->data)
        if (auto* t = dynamic_cast<TTFATMetricsData*>(d.get())) found.push_back(*t);
  return found;
}

/// Runs OpenAILLMService against a server that streams `sse`; returns the TTFAT reports.
Awaitable<std::vector<TTFATMetricsData>> run_openai(std::string sse) {
  auto ex = co_await asio::this_coro::executor;
  MockHttpResponse canned;
  canned.body = std::move(sse);
  canned.content_type = "text/event-stream";
  MockHttpServer server(ex, canned);
  OpenAILLMOptions options;
  options.api_key = "key";
  options.base_url = server.url("/v1");
  options.model = "gpt-test";
  auto llm = std::make_shared<OpenAILLMService>(std::move(options));
  llm->register_function("get_weather", [](FunctionCallParams& p) -> Awaitable<void> {
    co_await p.result_callback(json::object{{"ok", true}}, std::nullopt);
  });
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "hello"}}});
  PipelineParams params;
  params.enable_metrics = true;
  RunTestOptions run;
  run.frames_to_send = {std::make_shared<LLMContextFrame>(context), std::make_shared<SleepFrame>(0.5)};
  run.pipeline_params = params;
  auto result = co_await run_test(llm, std::move(run));
  std::vector<TTFATMetricsData> found;
  for (auto& f : result.down)
    if (auto* m = frame_cast<MetricsFrame>(f))
      for (auto& d : m->data)
        if (auto* t = dynamic_cast<TTFATMetricsData*>(d.get())) found.push_back(*t);
  co_return found;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(ttfat)

BOOST_AUTO_TEST_CASE(runs_from_the_request_start_and_reports_once) {
  FrameProcessorMetrics metrics;
  metrics.set_processor_name("LLM#0");
  metrics.set_model_name("gpt");
  BOOST_TEST(metrics.stop_ttfat_metrics(10.0) == nullptr);  // nothing armed yet
  metrics.start_ttfb_metrics(100.0, false);
  BOOST_TEST(metrics.stop_ttfat_metrics(100.2) == nullptr);  // armed only once the first byte arrived
  metrics.stop_ttfb_metrics(100.5);
  auto frame = metrics.stop_ttfat_metrics(101.5);
  BOOST_REQUIRE(frame && frame->data.size() == 1);
  auto* d = dynamic_cast<TTFATMetricsData*>(frame->data[0].get());
  BOOST_REQUIRE(d);
  BOOST_TEST(d->ttfat == 1.5, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(d->ttfb == 0.5, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(d->thinking_time == 1.0, boost::test_tools::tolerance(1e-9));
  BOOST_TEST(d->processor == "LLM#0");
  BOOST_TEST(d->model.value_or("") == "gpt");
  BOOST_TEST(metrics.stop_ttfat_metrics(102.0) == nullptr);  // only the first call per measurement counts
}

BOOST_AUTO_TEST_CASE(a_new_request_drops_the_measurement_an_interruption_left_armed) {
  FrameProcessorMetrics metrics;
  metrics.start_ttfb_metrics(100.0, false);
  metrics.stop_ttfb_metrics(100.5);
  metrics.start_ttfb_metrics(200.0, false);  // the first response was cut off before its first answer token
  BOOST_TEST(metrics.stop_ttfat_metrics(200.1) == nullptr);
  metrics.stop_ttfb_metrics(200.3);
  auto frame = metrics.stop_ttfat_metrics(200.9);
  BOOST_REQUIRE(frame);
  BOOST_TEST(dynamic_cast<TTFATMetricsData*>(frame->data[0].get())->ttfat == 0.9, boost::test_tools::tolerance(1e-9));
}

BOOST_AUTO_TEST_CASE(an_llm_reports_ttfat_at_its_first_text) {
  auto found = run_llm(false, false);
  BOOST_REQUIRE(found.size() == 1);  // two text pushes, one measurement
  BOOST_TEST(found[0].thinking_time >= 0.08);
  BOOST_TEST(found[0].ttfat >= found[0].ttfb + found[0].thinking_time - 1e-9);
}

BOOST_AUTO_TEST_CASE(a_turn_that_only_calls_a_function_ends_ttfat_at_the_call) {
  auto found = run_llm(true, false);
  BOOST_REQUIRE(found.size() == 1);
  BOOST_TEST(found[0].thinking_time >= 0.08);
}

BOOST_AUTO_TEST_CASE(a_speech_to_speech_service_reports_none) {
  BOOST_TEST(run_llm(false, true).empty());
}

BOOST_AUTO_TEST_CASE(openai_reports_ttfat_for_streamed_text) {
  auto found = run_sync(run_openai(
      "data: {\"choices\":[{\"delta\":{\"content\":\"Hi \"}}]}\n\n"
      "data: {\"choices\":[{\"delta\":{\"content\":\"there.\"}}]}\n\n"
      "data: [DONE]\n\n"));
  BOOST_TEST(found.size() == 1);
}

BOOST_AUTO_TEST_CASE(openai_reports_ttfat_at_the_first_tool_call_delta) {
  auto found = run_sync(run_openai(
      "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c1\",\"function\":"
      "{\"name\":\"get_weather\",\"arguments\":\"{}\"}}]}}]}\n\n"
      "data: [DONE]\n\n"));
  BOOST_TEST(found.size() == 1);
}

BOOST_AUTO_TEST_SUITE_END()
