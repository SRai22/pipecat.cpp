// Observers see frames flow through a pipeline without being part of it.
#pragma once

#include <cstdint>

#include "pipecat/frames/frames.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class FrameProcessor;
enum class FrameDirection { Downstream = 1, Upstream = 2 };

/// A frame being processed by a processor.
struct FrameProcessed {
  FrameProcessor* processor;
  FramePtr frame;
  FrameDirection direction;
  int64_t timestamp;
};

/// A frame pushed from one processor to the next.
struct FramePushed {
  FrameProcessor* source;
  FrameProcessor* destination;
  FramePtr frame;
  FrameDirection direction;
  int64_t timestamp;
  bool first_push = true;
};

/// A processor having been set up. Times are monotonic nanoseconds.
struct ProcessorSetUp {
  FrameProcessor* processor;
  int64_t started_at_ns;
  int64_t finished_at_ns;
};

/// Base class for pipeline observers.
///
/// A frame is pushed again by every processor that passes it along. By
/// default an observer sees every push; one created with
/// `observe_every_push = false` sees a frame only when first pushed.
class BaseObserver : public BaseObject {
 public:
  explicit BaseObserver(std::optional<std::string> name = std::nullopt, bool observe_every_push = true)
      : BaseObject(name ? *name : default_object_name("BaseObserver")), observe_every_push_(observe_every_push) {}

  bool observe_every_push() const { return observe_every_push_; }

  virtual Awaitable<void> on_process_frame(const FrameProcessed& data) { co_return; }
  virtual Awaitable<void> on_push_frame(const FramePushed& data) { co_return; }
  virtual Awaitable<void> on_processor_setup(const ProcessorSetUp& data) { co_return; }
  virtual Awaitable<void> on_pipeline_started() { co_return; }

 private:
  bool observe_every_push_;
};

}  // namespace pipecat
