// The smallest pipeline: a custom processor between the source and the sink,
// run by a PipelineWorker on a WorkerRunner. No network or API keys needed.

#include <cctype>
#include <iostream>

#include "pipecat/pipeline/pipeline.hpp"
#include "pipecat/pipeline/worker.hpp"
#include "pipecat/workers/runner.hpp"

using namespace pipecat;

namespace {

/// Prints text frames in upper case.
class ShoutProcessor : public FrameProcessor {
 public:
  ShoutProcessor() : FrameProcessor({}, "ShoutProcessor") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* text = frame_cast<TextFrame>(frame)) {
      std::string shout = text->text;
      for (auto& c : shout) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      std::cout << shout << "\n";
    }
    co_await push_frame(frame, direction);
  }
};

}  // namespace

int main() {
  run_main([]() -> Awaitable<void> {
    auto pipeline = std::make_shared<Pipeline>(std::vector<FrameProcessorPtr>{std::make_shared<ShoutProcessor>()});
    auto worker = std::make_shared<PipelineWorker>(pipeline);
    WorkerRunner runner(co_await asio::this_coro::executor);
    co_await runner.add_worker(worker);
    std::vector<FramePtr> frames{std::make_shared<TextFrame>("hello"), std::make_shared<TextFrame>("from pipecat c++"),
                                 std::make_shared<EndFrame>()};
    co_await worker->queue_frames(std::move(frames));
    co_await runner.run();
  });
  return 0;
}
