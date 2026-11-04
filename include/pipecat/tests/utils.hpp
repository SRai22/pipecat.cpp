// Test helpers, the counterpart of pipecat.tests.utils.
#pragma once

#include <future>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/utils/asyncio.hpp"

namespace pipecat {

/// Runs `coro` on a fresh io_context until it finishes, rethrowing its exception.
template <typename T>
T run_sync(Awaitable<T> coro) {
  asio::io_context ctx;
  auto fut = asio::co_spawn(ctx, std::move(coro), asio::use_future);
  ctx.run();
  return fut.get();
}

/// Not a real frame: `run_test` sleeps for `sleep` seconds when it meets one.
struct SleepFrame : SystemFrame {
  PIPECAT_FRAME(SleepFrame)
  explicit SleepFrame(double sleep = 0.2) : sleep(sleep) {}
  double sleep;
};

/// Records the frames that travel in `direction` and passes every frame on.
class QueuedFrameProcessor : public FrameProcessor {
 public:
  QueuedFrameProcessor(std::vector<FramePtr>& received, FrameDirection direction, bool ignore_start = true);
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  std::vector<FramePtr>& received_;
  FrameDirection direction_;
  bool ignore_start_;
};

struct RunTestOptions {
  std::vector<FramePtr> frames_to_send;
  FrameDirection frames_to_send_direction = FrameDirection::Downstream;
  /// When set, the received frames must match these types, in order.
  std::optional<std::vector<FrameTypeTest>> expected_down_frames;
  std::optional<std::vector<FrameTypeTest>> expected_up_frames;
  bool ignore_start = true;
  std::vector<std::shared_ptr<BaseObserver>> observers;
  PipelineParams pipeline_params;
  bool send_end_frame = true;
  double start_timeout = 1.0;
  bool enable_rtvi = false;
  /// Passed to the worker's RTVI observer when `enable_rtvi` is set.
  std::optional<RTVIObserverParams> rtvi_observer_params;
};

struct RunTestResult {
  std::vector<FramePtr> down;
  std::vector<FramePtr> up;
};

/// Runs `processor` in a pipeline worker, sends the frames and returns what
/// came out each end. Throws std::runtime_error if the expected types don't match.
Awaitable<RunTestResult> run_test(FrameProcessorPtr processor, RunTestOptions options);

/// Throws std::runtime_error unless `frames` match `expected` one to one.
void assert_frame_types(const std::vector<FramePtr>& frames, const std::vector<FrameTypeTest>& expected,
                        const std::string& label = "frames");

}  // namespace pipecat
