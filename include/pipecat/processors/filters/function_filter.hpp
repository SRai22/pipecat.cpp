// Passes frames on according to a function.
#pragma once

#include <functional>
#include <optional>

#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Lets a frame through when a function says so.
///
/// `StartFrame`, `EndFrame` and `CancelFrame` always pass, as do frames moving against `direction`
/// (every frame in both directions is filtered when `direction` is unset) and, unless
/// `filter_system_frames` is set, every system frame.
class FunctionFilter : public FrameProcessor {
 public:
  /// Returns true when the frame may pass.
  using Filter = std::function<Awaitable<bool>(const FramePtr&)>;

  explicit FunctionFilter(Filter filter, std::optional<FrameDirection> direction = FrameDirection::Downstream,
                          bool filter_system_frames = false, Options options = {});

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  bool should_pass_through(const FramePtr& frame, FrameDirection direction) const;

  Filter filter_;
  std::optional<FrameDirection> direction_;
  bool filter_system_frames_;
};

}  // namespace pipecat
