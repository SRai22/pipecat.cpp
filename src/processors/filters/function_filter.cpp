#include "pipecat/processors/filters/function_filter.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

FunctionFilter::FunctionFilter(Filter filter, std::optional<FrameDirection> direction, bool filter_system_frames,
                               Options options)
    : FrameProcessor(std::move(options), "FunctionFilter"),
      filter_(std::move(filter)),
      direction_(direction),
      filter_system_frames_(filter_system_frames) {}

bool FunctionFilter::should_pass_through(const FramePtr& frame, FrameDirection direction) const {
  if (direction_ && direction != *direction_) return true;
  if (is_any<StartFrame, EndFrame, CancelFrame>(frame)) return true;
  if (!filter_system_frames_ && is<SystemFrame>(frame)) return true;
  return false;
}

Awaitable<void> FunctionFilter::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);
  bool pass = should_pass_through(frame, direction);
  bool allowed = co_await filter_(frame);
  if (pass || allowed) co_await push_frame(frame, direction);
}

}  // namespace pipecat
