// Linear pipelines of frame processors.
#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

using PushFrameFn = std::function<Awaitable<void>(FramePtr, FrameDirection)>;

/// Base class for compound processors that set up and clean up their children.
class BasePipeline : public FrameProcessor {
 public:
  using FrameProcessor::FrameProcessor;

 protected:
  /// Sets the processors up concurrently. A processor that fails to set up
  /// reports a permanent error and the rest carry on.
  Awaitable<void> setup_processors(const std::vector<FrameProcessorPtr>& processors,
                                   const FrameProcessorSetup& setup);
  /// Cleans the processors up concurrently, best effort.
  Awaitable<void> cleanup_processors(const std::vector<FrameProcessorPtr>& processors);
};

/// Entry point of a pipeline: forwards downstream frames to the first
/// processor and upstream frames to `upstream_push_frame`.
class PipelineSource : public FrameProcessor {
 public:
  PipelineSource(PushFrameFn upstream_push_frame, std::optional<std::string> name = std::nullopt);
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  PushFrameFn upstream_push_frame_;
};

/// Exit point of a pipeline: forwards upstream frames to the last processor
/// and downstream frames to `downstream_push_frame`.
class PipelineSink : public FrameProcessor {
 public:
  PipelineSink(PushFrameFn downstream_push_frame, std::optional<std::string> name = std::nullopt);
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  PushFrameFn downstream_push_frame_;
};

/// Connects processors in sequence between a source and a sink.
class Pipeline : public BasePipeline {
 public:
  explicit Pipeline(std::vector<FrameProcessorPtr> processors, FrameProcessorPtr source = nullptr,
                    FrameProcessorPtr sink = nullptr, std::optional<std::string> name = std::nullopt);

  std::vector<FrameProcessorPtr> processors() const override { return processors_; }
  std::vector<FrameProcessor*> entry_processors() const override { return {source_.get()}; }
  std::vector<FrameProcessor*> processors_with_metrics() const override;

  FrameProcessor& source() const { return *source_; }
  FrameProcessor& sink() const { return *sink_; }

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  FrameProcessorPtr source_;
  FrameProcessorPtr sink_;
  std::vector<FrameProcessorPtr> processors_;
};

}  // namespace pipecat
