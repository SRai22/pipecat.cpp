// Test helpers, the counterpart of pipecat.tests.utils.
#pragma once

#include <functional>
#include <future>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Runs `coro` on a fresh io_context until it finishes, rethrowing its exception.
template <typename T>
T run_sync(Awaitable<T> coro) {
  asio::io_context ctx;
  auto fut = asio::co_spawn(ctx, std::move(coro), asio::use_future);
  ctx.run();
  return fut.get();
}

/// Polls `until` every few milliseconds and returns true as soon as it holds, false after `timeout_secs`.
/// Wait for an expected event with this, not a fixed sleep; a sleep only suits "nothing happens" checks.
Awaitable<bool> wait_until(std::function<bool()> until, double timeout_secs = 5.0);

struct RunTestResult {
  std::vector<FramePtr> down;
  std::vector<FramePtr> up;
};

/// Not a real frame: `run_test` sleeps for `sleep` seconds when it meets one. With `until` set it
/// instead waits for that to hold and `sleep` is only the timeout (see `wait_until_frame`).
struct SleepFrame : SystemFrame {
  PIPECAT_FRAME_INLINE(SleepFrame)
  explicit SleepFrame(double sleep = 0.2) : sleep(sleep) {}
  double sleep;
  std::function<bool(const RunTestResult&)> until;
};

/// A `run_test` step that waits until `until(frames received so far)` holds, or `timeout_secs` passes.
inline FramePtr wait_until_frame(std::function<bool(const RunTestResult&)> until, double timeout_secs = 5.0) {
  auto frame = std::make_shared<SleepFrame>(timeout_secs);
  frame->until = std::move(until);
  return frame;
}

/// Same, for a condition that does not look at the received frames.
inline FramePtr wait_until_frame(std::function<bool()> until, double timeout_secs = 5.0) {
  return wait_until_frame([until = std::move(until)](const RunTestResult&) { return until(); }, timeout_secs);
}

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

/// Runs `processor` in a pipeline worker, sends the frames and returns what
/// came out each end. Throws std::runtime_error if the expected types don't match.
Awaitable<RunTestResult> run_test(FrameProcessorPtr processor, RunTestOptions options);

/// Throws std::runtime_error unless `frames` match `expected` one to one.
void assert_frame_types(const std::vector<FramePtr>& frames, const std::vector<FrameTypeTest>& expected,
                        const std::string& label = "frames");

}  // namespace pipecat
