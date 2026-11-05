#include "pipecat/testing/utils.hpp"

#include <chrono>
#include <stdexcept>

#include "pipecat/workers/runner.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

QueuedFrameProcessor::QueuedFrameProcessor(std::vector<FramePtr>& received, FrameDirection direction,
                                           bool ignore_start)
    : FrameProcessor({}, "QueuedFrameProcessor"), received_(received), direction_(direction), ignore_start_(ignore_start) {}

Awaitable<void> QueuedFrameProcessor::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);
  if (direction == direction_ && !(ignore_start_ && is<StartFrame>(frame))) received_.push_back(frame);
  co_await push_frame(frame, direction);
}

void assert_frame_types(const std::vector<FramePtr>& frames, const std::vector<FrameTypeTest>& expected,
                        const std::string& label) {
  bool ok = frames.size() == expected.size();
  for (size_t i = 0; ok && i < frames.size(); ++i) ok = expected[i](frames[i]);
  if (!ok) {
    std::string got;
    for (auto& f : frames) got += std::string(f->type_name()) + ", ";
    throw std::runtime_error(label + ": received [" + got + "] (" + std::to_string(frames.size()) +
                             " frames), expected " + std::to_string(expected.size()));
  }
}

Awaitable<bool> wait_until(std::function<bool()> until, double timeout_secs) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_secs);
  while (!until()) {
    if (std::chrono::steady_clock::now() >= deadline) co_return false;
    co_await sleep(Seconds(0.005));
  }
  co_return true;
}

Awaitable<RunTestResult> run_test(FrameProcessorPtr processor, RunTestOptions options) {
  auto result = std::make_shared<RunTestResult>();
  auto source = std::make_shared<QueuedFrameProcessor>(result->up, FrameDirection::Upstream, options.ignore_start);
  auto sink = std::make_shared<QueuedFrameProcessor>(result->down, FrameDirection::Downstream, options.ignore_start);
  auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{source, processor, sink});

  PipelineWorkerOptions wo;
  wo.cancel_on_idle_timeout = false;
  wo.observers = options.observers;
  wo.params = options.pipeline_params;
  wo.enable_rtvi = options.enable_rtvi;
  wo.rtvi_observer_params = options.rtvi_observer_params;
  auto worker = std::make_shared<PipelineWorker>(pipeline, std::move(wo));

  auto started = std::make_shared<Event>();
  worker->add_event_handler("on_pipeline_started", [started](FramePtr) { started->set(); });

  auto ex = co_await asio::this_coro::executor;
  WorkerRunner runner(ex, {.handle_sigint = false});
  co_await runner.add_worker(worker);

  auto push_frames = [&]() -> Awaitable<void> {
    co_await wait_for(started->wait(), Seconds(options.start_timeout));
    for (auto& f : options.frames_to_send) {
      if (auto* s = frame_cast<SleepFrame>(f)) {
        if (s->until) co_await wait_until([&] { return s->until(*result); }, s->sleep);
        else co_await sleep(Seconds(s->sleep));
      } else {
        co_await worker->queue_frame(f, options.frames_to_send_direction);
      }
    }
    if (options.send_end_frame) co_await worker->queue_frame(std::make_shared<EndFrame>());
  };

  std::exception_ptr push_error;
  auto pusher = [&]() -> Awaitable<void> {
    try {
      co_await push_frames();
    } catch (...) {
      push_error = std::current_exception();
    }
    if (push_error) co_await runner.cancel("push failed");
  };
  using namespace asio::experimental::awaitable_operators;
  co_await (runner.run() && pusher());
  if (push_error) std::rethrow_exception(push_error);

  if (options.send_end_frame) std::erase_if(result->down, [](const FramePtr& f) { return is<EndFrame>(f); });
  if (options.expected_down_frames) assert_frame_types(result->down, *options.expected_down_frames, "DOWN frames");
  if (options.expected_up_frames) assert_frame_types(result->up, *options.expected_up_frames, "UP frames");
  co_return *result;
}

}  // namespace pipecat
