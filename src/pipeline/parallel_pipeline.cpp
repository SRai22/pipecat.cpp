#include "pipecat/pipeline/parallel_pipeline.hpp"

#include <algorithm>
#include <stdexcept>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

ParallelPipeline::ParallelPipeline(std::vector<std::vector<FrameProcessorPtr>> branches,
                                   std::optional<std::string> name)
    : BasePipeline({.name = std::move(name)}, "ParallelPipeline") {
  if (branches.empty()) throw std::invalid_argument("ParallelPipeline needs at least one branch");
  auto up = [this](FramePtr f, FrameDirection d) { return parallel_push_frame(std::move(f), d); };
  auto down = [this](FramePtr f, FrameDirection d) { return pipeline_sink_push_frame(std::move(f), d); };
  for (auto& processors : branches) {
    auto n = std::to_string(pipelines_.size());
    // A source before and a sink after each branch control what leaves it.
    auto source = std::make_shared<PipelineSource>(up, this->name() + "::Source" + n);
    auto sink = std::make_shared<PipelineSink>(down, this->name() + "::Sink" + n);
    pipelines_.push_back(std::make_shared<Pipeline>(std::move(processors), source, sink));
  }
}

std::vector<FrameProcessor*> ParallelPipeline::entry_processors() const {
  std::vector<FrameProcessor*> out;
  for (auto& p : pipelines_) out.push_back(p.get());
  return out;
}

std::vector<FrameProcessor*> ParallelPipeline::processors_with_metrics() const {
  std::vector<FrameProcessor*> out;
  for (auto& p : pipelines_) {
    auto sub = p->processors_with_metrics();
    out.insert(out.end(), sub.begin(), sub.end());
  }
  return out;
}

Awaitable<void> ParallelPipeline::setup(const FrameProcessorSetup& setup) {
  co_await BasePipeline::setup(setup);
  setup_finished();
  co_await setup_processors(pipelines_, setup);
}

Awaitable<void> ParallelPipeline::cleanup() {
  co_await BasePipeline::cleanup();
  co_await cleanup_processors(pipelines_);
}

Awaitable<void> ParallelPipeline::process_frame(FramePtr frame, FrameDirection direction) {
  co_await BasePipeline::process_frame(frame, direction);

  // StartFrame must reach every branch before anything else does, EndFrame
  // must not let downstream shut down while a branch still flushes, and the
  // worker treats a CancelFrame at the sink as cancellation done. So these
  // leave only once every branch has processed them.
  if (is_any<StartFrame, EndFrame, CancelFrame>(frame)) {
    frame_counter_[frame->id] = pipelines_.size();
    synchronizing_ = true;
    co_await pause_processing_system_frames();
    co_await pause_processing_frames();
  }
  for (auto& p : pipelines_) co_await p->queue_frame(frame, direction);
}

Awaitable<void> ParallelPipeline::parallel_push_frame(FramePtr frame, FrameDirection direction) {
  if (seen_ids_.contains(frame->id)) co_return;
  seen_ids_.emplace(frame->id, frame);
  if (seen_ids_.size() > prune_seen_at_) {
    // Ids are never reused, so a dead frame's entry can go.
    std::erase_if(seen_ids_, [](auto& entry) { return entry.second.expired(); });
    prune_seen_at_ = std::max<size_t>(1024, seen_ids_.size() * 2);
  }
  if (synchronizing_) {
    buffered_frames_.emplace_back(std::move(frame), direction);
  } else {
    co_await push_frame(std::move(frame), direction);
  }
}

Awaitable<void> ParallelPipeline::pipeline_sink_push_frame(FramePtr frame, FrameDirection direction) {
  if (!is_any<StartFrame, EndFrame, CancelFrame>(frame)) {
    co_await parallel_push_frame(frame, direction);
    co_return;
  }
  size_t counter = frame_counter_.contains(frame->id) ? frame_counter_[frame->id] : 0;
  if (counter > 0) counter = --frame_counter_[frame->id];
  if (counter != 0) co_return;
  frame_counter_.erase(frame->id);
  synchronizing_ = false;
  if (is<StartFrame>(frame)) {
    co_await parallel_push_frame(frame, direction);
    co_await flush_buffered_frames();
  } else {
    co_await flush_buffered_frames();
    co_await parallel_push_frame(frame, direction);
  }
  co_await resume_processing_system_frames();
  co_await resume_processing_frames();
}

Awaitable<void> ParallelPipeline::flush_buffered_frames() {
  while (!buffered_frames_.empty()) {
    auto [frame, direction] = std::move(buffered_frames_.front());
    buffered_frames_.pop_front();
    co_await push_frame(frame, direction);
  }
}

}  // namespace pipecat
