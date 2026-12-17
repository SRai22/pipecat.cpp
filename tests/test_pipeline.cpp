#include <boost/test/unit_test.hpp>

#include "pipecat/pipeline/parallel_pipeline.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

/// Uppercases text frames.
class UpperProcessor : public FrameProcessor {
 public:
  UpperProcessor() : FrameProcessor({}, "UpperProcessor") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* t = frame_cast<TextFrame>(frame)) {
      std::string up = t->text;
      for (auto& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      co_await push_frame(std::make_shared<TextFrame>(up), direction);
    } else {
      co_await push_frame(frame, direction);
    }
  }
};

/// Takes a while on each text frame, so interruptions can catch it mid-way.
class SlowProcessor : public FrameProcessor {
 public:
  SlowProcessor() : FrameProcessor({}, "SlowProcessor") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (is<TextFrame>(frame)) co_await sleep(Seconds(0.1));
    co_await push_frame(frame, direction);
  }
};

/// Takes 50 ms on each camera frame, which it handles right away as a system frame.
class SlowVideoProcessor : public FrameProcessor {
 public:
  explicit SlowVideoProcessor(FrameTypeTest keep_latest = {})
      : FrameProcessor({.keep_latest = std::move(keep_latest)}, "SlowVideoProcessor") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (is<UserImageRawFrame>(frame)) co_await sleep(Seconds(0.05));
    co_await push_frame(frame, direction);
  }
};

/// `count` camera frames numbered in their metadata, as a camera sends them; `request` makes each answer an image request.
std::vector<FramePtr> camera_frames(int count, bool request = false) {
  std::vector<FramePtr> frames;
  for (int i = 0; i < count; ++i) {
    auto frame = std::make_shared<UserImageRawFrame>();
    frame->metadata["n"] = i;
    if (request) frame->request = std::make_shared<UserImageRequestFrame>();
    frames.push_back(frame);
  }
  return frames;
}

std::vector<int> numbers_of(const std::vector<FramePtr>& frames) {
  std::vector<int> numbers;
  for (const auto& f : frames)
    if (is<UserImageRawFrame>(f)) numbers.push_back(static_cast<int>(f->metadata.at("n").as_int64()));
  return numbers;
}

/// Pushes an error upstream on every text frame.
class FailingProcessor : public FrameProcessor {
 public:
  FailingProcessor() : FrameProcessor({}, "FailingProcessor") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (is<TextFrame>(frame)) throw std::runtime_error("boom");
    co_await push_frame(frame, direction);
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(pipeline)

BOOST_AUTO_TEST_CASE(passes_frames_through) {
  auto result = run_sync(run_test(std::make_shared<UpperProcessor>(),
                                  {.frames_to_send = {std::make_shared<TextFrame>("hello"),
                                                      std::make_shared<TextFrame>("world")},
                                   .expected_down_frames = std::vector{frame_type<TextFrame>(), frame_type<TextFrame>()}}));
  BOOST_TEST(frame_cast<TextFrame>(result.down[0])->text == "HELLO");
  BOOST_TEST(frame_cast<TextFrame>(result.down[1])->text == "WORLD");
}

BOOST_AUTO_TEST_CASE(nested_pipeline) {
  auto inner = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<UpperProcessor>()});
  auto result = run_sync(run_test(inner, {.frames_to_send = {std::make_shared<TextFrame>("abc")},
                                          .expected_down_frames = std::vector{frame_type<TextFrame>()}}));
  BOOST_TEST(frame_cast<TextFrame>(result.down[0])->text == "ABC");
}

BOOST_AUTO_TEST_CASE(system_frames_overtake_queued_frames) {
  // The slow processor is still busy with the first text frame when the
  // system frame arrives; it is processed (and forwarded) right away.
  auto result = run_sync(run_test(
      std::make_shared<SlowProcessor>(),
      {.frames_to_send = {std::make_shared<TextFrame>("a"), std::make_shared<TextFrame>("b"),
                          std::make_shared<UserStartedSpeakingFrame>()},
       .expected_down_frames = std::vector{frame_type<UserStartedSpeakingFrame>(), frame_type<TextFrame>(),
                                           frame_type<TextFrame>()}}));
}

BOOST_AUTO_TEST_CASE(interruption_drops_queued_frames) {
  auto end = std::make_shared<EndFrame>();
  auto result = run_sync(run_test(
      std::make_shared<SlowProcessor>(),
      {.frames_to_send = {std::make_shared<TextFrame>("a"), std::make_shared<TextFrame>("b"),
                          std::make_shared<SleepFrame>(0.05), std::make_shared<InterruptionFrame>(),
                          std::make_shared<SleepFrame>(0.05)},
       .expected_down_frames = std::vector{frame_type<InterruptionFrame>()}}));
}

BOOST_AUTO_TEST_CASE(uninterruptible_frames_survive_interruptions) {
  auto keep = std::make_shared<TextFrame>("keep");
  keep->interruptible = false;
  auto result = run_sync(run_test(
      std::make_shared<SlowProcessor>(),
      {.frames_to_send = {std::make_shared<TextFrame>("a"), keep, std::make_shared<SleepFrame>(0.05),
                          std::make_shared<InterruptionFrame>(), std::make_shared<SleepFrame>(0.2)},
       .expected_down_frames = std::vector{frame_type<InterruptionFrame>(), frame_type<TextFrame>()}}));
  BOOST_TEST(frame_cast<TextFrame>(result.down[1])->text == "keep");
}

BOOST_AUTO_TEST_CASE(errors_travel_upstream) {
  auto result = run_sync(run_test(std::make_shared<FailingProcessor>(),
                                  {.frames_to_send = {std::make_shared<TextFrame>("x")},
                                   .expected_down_frames = std::vector<FrameTypeTest>{},
                                   .expected_up_frames = std::vector{frame_type<ErrorFrame>()}}));
  BOOST_TEST(frame_cast<ErrorFrame>(result.up[0])->error.find("boom") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(upstream_frames_from_the_end) {
  auto result = run_sync(run_test(std::make_shared<UpperProcessor>(),
                                  {.frames_to_send = {std::make_shared<TextFrame>("up")},
                                   .frames_to_send_direction = FrameDirection::Upstream,
                                   .expected_up_frames = std::vector{frame_type<TextFrame>()}}));
  BOOST_TEST(frame_cast<TextFrame>(result.up[0])->text == "UP");
}

BOOST_AUTO_TEST_CASE(cancel_frame_ends_the_worker) {
  auto result = run_sync(run_test(std::make_shared<UpperProcessor>(),
                                  {.frames_to_send = {std::make_shared<CancelFrame>()}, .send_end_frame = false}));
  BOOST_TEST(!result.down.empty());
  BOOST_TEST(is<CancelFrame>(result.down.back()));
}

BOOST_AUTO_TEST_CASE(flush_pipeline_waits_for_frames) {
  run_sync([]() -> Awaitable<void> {
    std::vector<FramePtr> down;
    auto sink = std::make_shared<QueuedFrameProcessor>(down, FrameDirection::Downstream);
    auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<SlowProcessor>(), sink});
    auto worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
    WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
    co_await runner.add_worker(worker);
    bool drained = false;
    size_t texts = 0;
    worker->add_event_handler("on_pipeline_started", [&](FramePtr) -> Awaitable<void> {
      std::vector<FramePtr> frames{std::make_shared<TextFrame>("1"), std::make_shared<TextFrame>("2")};
      co_await worker->queue_frames(std::move(frames));
      drained = co_await worker->flush_pipeline();
      for (auto& f : down) texts += is<TextFrame>(f);
      co_await worker->stop_when_done();
    });
    co_await runner.run();
    BOOST_TEST(drained);
    BOOST_TEST(texts == 2u);
  }());
}

BOOST_AUTO_TEST_CASE(flush_pipeline_reports_the_flush_and_takes_a_probe) {
  run_sync([]() -> Awaitable<void> {
    auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<SlowProcessor>()});
    auto worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
    WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
    co_await runner.add_worker(worker);
    uint64_t reported = 0;
    worker->add_event_handler("on_pipeline_flushed", [&](std::shared_ptr<PipelineFlushFrame> f) -> Awaitable<void> {
      reported = f->flush_id;
      co_return;
    });
    auto probe = std::make_shared<PipelineFlushFrame>();
    bool drained = false;
    worker->add_event_handler("on_pipeline_started", [&](FramePtr) -> Awaitable<void> {
      drained = co_await worker->flush_pipeline(5.0, probe);
      co_await worker->stop_when_done();
    });
    co_await runner.run();
    BOOST_TEST(drained);
    BOOST_TEST(reported == probe->flush_id);
  }());
}

BOOST_AUTO_TEST_CASE(jobs_between_workers) {
  run_sync([]() -> Awaitable<void> {
    WorkerRunner runner(co_await asio::this_coro::executor, {.handle_sigint = false});
    auto helper = std::make_shared<BaseWorker>("helper");
    helper->register_job("double", [](const BusJobRequestMessage& req) -> Awaitable<std::optional<json::object>> {
      auto v = req.payload->at("value").as_int64();
      co_return json::object{{"value", v * 2}};
    });
    auto boss = std::make_shared<BaseWorker>("boss");
    std::optional<JobResult> result;
    boss->add_event_handler("on_activated", [&](std::optional<json::object>) -> Awaitable<void> {
      std::vector<std::string> names{"helper"};
      co_await boss->watch_workers(names);
    });
    boss->add_event_handler("on_worker_ready", [&](WorkerReadyData d) -> Awaitable<void> {
      result = co_await boss->request_job("helper", "double", json::object{{"value", 21}}, Seconds(2));
      co_await runner.end("done");
    });
    std::vector<std::shared_ptr<BaseWorker>> workers{helper, boss};
    co_await runner.add_workers(std::move(workers));
    co_await runner.run();
    BOOST_REQUIRE(result.has_value());
    BOOST_TEST((result->status == JobStatus::Completed));
    BOOST_TEST(result->response->at("value").as_int64() == 42);
  }());
}

BOOST_AUTO_TEST_CASE(without_keep_latest_a_slow_stage_builds_a_backlog) {
  auto result = run_sync(run_test(std::make_shared<SlowVideoProcessor>(), {.frames_to_send = camera_frames(10)}));
  BOOST_TEST(numbers_of(result.down).size() == 10u);
}

BOOST_AUTO_TEST_CASE(keep_latest_skips_ahead_to_the_newest_frame) {
  auto stage = std::make_shared<SlowVideoProcessor>(droppable_video());
  auto result = run_sync(run_test(stage, {.frames_to_send = camera_frames(20)}));
  auto numbers = numbers_of(result.down);
  BOOST_REQUIRE(!numbers.empty());
  BOOST_TEST(numbers.size() <= 3u);
  BOOST_TEST(numbers.back() == 19);  // the newest is never the one dropped
  BOOST_TEST(std::is_sorted(numbers.begin(), numbers.end()));
  BOOST_TEST(stage->dropped_frames() + numbers.size() == 20u);
}

BOOST_AUTO_TEST_CASE(keep_latest_never_drops_a_frame_that_answers_a_request) {
  auto stage = std::make_shared<SlowVideoProcessor>(droppable_video());
  auto result = run_sync(run_test(stage, {.frames_to_send = camera_frames(8, true)}));
  BOOST_TEST(numbers_of(result.down).size() == 8u);
  BOOST_TEST(stage->dropped_frames() == 0u);
}

BOOST_AUTO_TEST_CASE(keep_latest_leaves_other_frames_alone) {
  auto frames = camera_frames(6);
  frames.insert(frames.begin() + 2, std::make_shared<TextFrame>("a"));
  frames.insert(frames.begin() + 5, std::make_shared<TextFrame>("b"));
  auto result = run_sync(run_test(std::make_shared<SlowVideoProcessor>(droppable_video()), {.frames_to_send = frames}));
  std::vector<std::string> texts;
  for (const auto& f : result.down)
    if (auto* t = frame_cast<TextFrame>(f)) texts.push_back(t->text);
  BOOST_TEST((texts == std::vector<std::string>{"a", "b"}));
  BOOST_TEST(numbers_of(result.down).back() == 5);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(parallel)

BOOST_AUTO_TEST_CASE(each_branch_sees_every_frame_once_out) {
  // Both branches uppercase; identical outputs are distinct frames, so both leave.
  auto parallel = std::make_shared<ParallelPipeline>(std::vector<std::vector<FrameProcessorPtr>>{
      {std::make_shared<UpperProcessor>()}, {std::make_shared<SlowProcessor>()}});
  auto result = run_sync(run_test(parallel, {.frames_to_send = {std::make_shared<TextFrame>("hi")}}));
  int upper = 0, original = 0;
  for (auto& f : result.down) {
    if (auto* t = frame_cast<TextFrame>(f)) (t->text == "HI" ? upper : original)++;
  }
  BOOST_TEST(upper == 1);
  BOOST_TEST(original == 1);
}

BOOST_AUTO_TEST_CASE(end_frame_waits_for_slow_branch) {
  auto parallel = std::make_shared<ParallelPipeline>(std::vector<std::vector<FrameProcessorPtr>>{
      {std::make_shared<UpperProcessor>()}, {std::make_shared<SlowProcessor>()}});
  // The EndFrame is queued right behind the text; the slow branch's text must
  // still get out before the pipeline ends.
  auto result = run_sync(run_test(parallel, {.frames_to_send = {std::make_shared<TextFrame>("x")},
                                             .expected_down_frames = std::vector{frame_type<TextFrame>(),
                                                                                 frame_type<TextFrame>()}}));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(worker_lifecycle)

/// Never finishes setting up.
class HangingSetupProcessor : public FrameProcessor {
 public:
  HangingSetupProcessor() : FrameProcessor({}, "HangingSetupProcessor") {}
  Awaitable<void> setup(const FrameProcessorSetup& setup) override {
    co_await FrameProcessor::setup(setup);
    Event never;
    co_await never.wait();
  }
};

BOOST_AUTO_TEST_CASE(cancel_during_setup_finishes) {
  run_sync([]() -> Awaitable<void> {
    TaskManager tm(co_await asio::this_coro::executor);
    auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<HangingSetupProcessor>()});
    auto worker = std::make_shared<PipelineWorker>(pipeline, PipelineWorkerOptions{.idle_timeout_secs = std::nullopt});
    auto task = tm.create_task(worker->run(WorkerParams{&tm}), "worker");
    co_await sleep(Seconds(0.05));
    co_await tm.cancel_task(task, Seconds(3));
    BOOST_TEST(task->done);
    BOOST_TEST(worker->has_finished());
  }());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(processor_ref)

BOOST_AUTO_TEST_CASE(an_error_frame_outlives_its_processor) {
  auto error = std::make_shared<ErrorFrame>("boom");
  std::string name;
  {
    auto processor = std::make_shared<UpperProcessor>();
    error->processor = processor.get();
    name = processor->name();
    BOOST_TEST((error->processor.lock() == processor));
    BOOST_TEST((error->processor == processor.get()));
  }
  BOOST_TEST(!error->processor.lock());
  BOOST_TEST(error->processor.name() == name);  // still there for the log line
  BOOST_TEST(bool(error->processor));
  auto other = std::make_shared<UpperProcessor>();  // may reuse the address; ids never repeat
  BOOST_TEST(!(error->processor == other.get()));
}

BOOST_AUTO_TEST_CASE(an_unset_reference_matches_only_null) {
  ProcessorRef ref;
  auto processor = std::make_shared<UpperProcessor>();
  BOOST_TEST(!ref);
  BOOST_TEST((ref == nullptr));
  BOOST_TEST(!(ref == processor.get()));
}

BOOST_AUTO_TEST_SUITE_END()
