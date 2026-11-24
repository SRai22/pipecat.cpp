// Test helper: a processor that records the errors it pushes and whether it stayed usable.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/errors.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// One error a processor pushed, with the verdict that came with it.
struct RecordedError {
  std::string message;
  ErrorCategory category = ErrorCategory::Unknown;
  bool forced_permanent = false;  ///< the caller forced the permanent treatment
  bool usable_after = true;       ///< `is_usable()` once the error was handled
  /// Whether the error made, or would have made, the processor unusable.
  bool permanent() const { return forced_permanent || is_permanent(category); }
};

/// A processor with nothing to process. `attach()` gives it a TaskManager so connections can run tasks on it.
class HealthProbe : public FrameProcessor {
 public:
  HealthProbe() : FrameProcessor({}, "HealthProbe") {}

  Awaitable<void> attach(TaskManager& task_manager) {
    FrameProcessorSetup setup;
    setup.task_manager = &task_manager;
    co_await FrameProcessor::setup(setup);
  }

  std::vector<RecordedError> errors;

  /// Nothing is linked to the probe, so frames go nowhere.
  Awaitable<void> push_frame(FramePtr, FrameDirection = FrameDirection::Downstream) override { co_return; }

  Awaitable<void> push_error_frame(std::shared_ptr<ErrorFrame> error, bool force_treat_as_permanent = false) override {
    co_await FrameProcessor::push_error_frame(error, force_treat_as_permanent);
    errors.push_back({error->error, error->category.value_or(ErrorCategory::Unknown), force_treat_as_permanent,
                      is_usable()});
  }
};

}  // namespace pipecat
