#include "pipecat/pipeline/pipeline.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

Awaitable<void> BasePipeline::setup_processors(const std::vector<FrameProcessorPtr>& processors,
                                               const FrameProcessorSetup& setup) {
  // Hold every StartFrame before any setup runs, so the StartFrame can't get
  // past a processor whose setup() hasn't begun yet.
  for (auto& p : processors) p->setup_started();

  std::vector<Task> tasks;
  for (auto& p : processors) {
    auto run = [](FrameProcessorPtr p, FrameProcessorSetup setup) -> Awaitable<void> {
      int64_t started = monotonic_ns();
      std::exception_ptr error;
      try {
        co_await p->setup(setup);
      } catch (...) {
        error = std::current_exception();
      }
      if (error) {
        if (is_cancellation(error)) std::rethrow_exception(error);
        co_await p->push_error("Error setting up processor: " + exception_message(error), error, false,
                               std::nullopt, true);
      }
      if (setup.observer) co_await setup.observer->on_processor_setup(ProcessorSetUp{p.get(), started, monotonic_ns()});
      p->setup_finished();
    };
    tasks.push_back(create_task(run(p, setup), "setup::" + p->name()));
  }
  // Cancelling setup cancels every processor's setup, as asyncio.gather does.
  std::exception_ptr error;
  try {
    for (auto& t : tasks) co_await wait_task(t);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    for (auto& t : tasks) request_cancel(t);
    std::rethrow_exception(error);
  }
}

Awaitable<void> BasePipeline::cleanup_processors(const std::vector<FrameProcessorPtr>& processors) {
  std::vector<Task> tasks;
  for (auto& p : processors) {
    auto run = [](FrameProcessorPtr p) -> Awaitable<void> {
      std::exception_ptr error;
      try {
        co_await p->cleanup();
      } catch (...) {
        error = std::current_exception();
      }
      if (error && !is_cancellation(error)) logger::error("Error cleaning up {}: {}", p->name(), exception_message(error));
    };
    tasks.push_back(create_task(run(p), "cleanup::" + p->name()));
  }
  for (auto& t : tasks) co_await wait_task(t);
}

PipelineSource::PipelineSource(PushFrameFn upstream_push_frame, std::optional<std::string> name)
    : FrameProcessor({.name = std::move(name), .enable_direct_mode = true}, "PipelineSource"),
      upstream_push_frame_(std::move(upstream_push_frame)) {}

Awaitable<void> PipelineSource::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);
  if (direction == FrameDirection::Upstream) {
    co_await upstream_push_frame_(frame, direction);
  } else {
    co_await push_frame(frame, direction);
  }
}

PipelineSink::PipelineSink(PushFrameFn downstream_push_frame, std::optional<std::string> name)
    : FrameProcessor({.name = std::move(name), .enable_direct_mode = true}, "PipelineSink"),
      downstream_push_frame_(std::move(downstream_push_frame)) {}

Awaitable<void> PipelineSink::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);
  if (direction == FrameDirection::Upstream) {
    co_await push_frame(frame, direction);
  } else {
    co_await downstream_push_frame_(frame, direction);
  }
}

Pipeline::Pipeline(std::vector<FrameProcessorPtr> processors, FrameProcessorPtr source, FrameProcessorPtr sink,
                   std::optional<std::string> name)
    : BasePipeline({.name = std::move(name), .enable_direct_mode = true}, "Pipeline") {
  auto push = [this](FramePtr f, FrameDirection d) { return push_frame(std::move(f), d); };
  source_ = source ? std::move(source) : std::make_shared<PipelineSource>(push, this->name() + "::Source");
  sink_ = sink ? std::move(sink) : std::make_shared<PipelineSink>(push, this->name() + "::Sink");
  processors_.push_back(source_);
  for (auto& p : processors) processors_.push_back(std::move(p));
  processors_.push_back(sink_);
  for (size_t i = 0; i + 1 < processors_.size(); ++i) processors_[i]->link(processors_[i + 1].get());
}

std::vector<FrameProcessor*> Pipeline::processors_with_metrics() const {
  std::vector<FrameProcessor*> out;
  for (auto& p : processors_) {
    if (p->can_generate_metrics()) out.push_back(p.get());
    auto sub = p->processors_with_metrics();
    out.insert(out.end(), sub.begin(), sub.end());
  }
  return out;
}

Awaitable<void> Pipeline::setup(const FrameProcessorSetup& setup) {
  co_await BasePipeline::setup(setup);
  setup_finished();
  co_await setup_processors(processors_, setup);
}

Awaitable<void> Pipeline::cleanup() {
  co_await BasePipeline::cleanup();
  co_await cleanup_processors(processors_);
}

Awaitable<void> Pipeline::process_frame(FramePtr frame, FrameDirection direction) {
  co_await BasePipeline::process_frame(frame, direction);
  if (direction == FrameDirection::Downstream) {
    co_await source_->queue_frame(frame, FrameDirection::Downstream);
  } else {
    co_await sink_->queue_frame(frame, FrameDirection::Upstream);
  }
}

}  // namespace pipecat
