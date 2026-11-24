// Runs several branches of processors side by side.
#pragma once

#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pipecat/pipeline/pipeline.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Sends every frame into each branch and lets the branches' output out once.
///
/// StartFrame, EndFrame and CancelFrame are synchronized: they leave only
/// after every branch has processed them, and frames other branches produce
/// meanwhile are held back until then.
class ParallelPipeline : public BasePipeline {
 public:
  explicit ParallelPipeline(std::vector<std::vector<FrameProcessorPtr>> branches,
                            std::optional<std::string> name = std::nullopt);

  std::vector<FrameProcessorPtr> processors() const override { return pipelines_; }
  std::vector<FrameProcessor*> entry_processors() const override;
  std::vector<FrameProcessor*> processors_with_metrics() const override;

  Awaitable<void> setup(const FrameProcessorSetup& setup) override;
  Awaitable<void> cleanup() override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  Awaitable<void> parallel_push_frame(FramePtr frame, FrameDirection direction);
  Awaitable<void> pipeline_sink_push_frame(FramePtr frame, FrameDirection direction);
  Awaitable<void> flush_buffered_frames();

  std::vector<FrameProcessorPtr> pipelines_;
  // Frames already pushed by a branch, held weakly so the set only keeps ids of live frames.
  std::unordered_map<uint64_t, std::weak_ptr<Frame>> seen_ids_;
  size_t prune_seen_at_ = 1024;
  std::map<uint64_t, size_t> frame_counter_;
  bool synchronizing_ = false;
  std::deque<std::pair<FramePtr, FrameDirection>> buffered_frames_;
};

}  // namespace pipecat
