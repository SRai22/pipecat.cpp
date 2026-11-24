// Fans pipeline events out to observers, each in a task of its own.
#pragma once

#include <deque>
#include <memory>
#include <unordered_set>
#include <variant>
#include <vector>

#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Proxies observer callbacks through a queue per observer, so a slow
/// observer never holds the pipeline up.
class WorkerObserver : public BaseObserver {
 public:
  explicit WorkerObserver(std::vector<std::shared_ptr<BaseObserver>> observers = {});

  void add_observer(std::shared_ptr<BaseObserver> observer);
  Awaitable<void> remove_observer(const std::shared_ptr<BaseObserver>& observer);

  Awaitable<void> setup(TaskManager& task_manager) override;
  Awaitable<void> cleanup() override;

  Awaitable<void> on_pipeline_started() override;
  Awaitable<void> on_process_frame(const FrameProcessed& data) override;
  Awaitable<void> on_push_frame(const FramePushed& data) override;
  Awaitable<void> on_processor_setup(const ProcessorSetUp& data) override;

 private:
  struct PipelineStarted {};
  using Item = std::variant<PipelineStarted, FrameProcessed, FramePushed, ProcessorSetUp>;
  struct Proxy {
    std::shared_ptr<BaseObserver> observer;
    Queue<Item> queue;
    Task task;
    bool removed = false;
  };

  void start_proxy(Proxy& proxy);
  Awaitable<void> proxy_task_handler(Proxy* proxy);
  void send_to_proxies(const Item& item);

  std::vector<std::unique_ptr<Proxy>> proxies_;
  // Removed proxies, kept alive until cleanup: one removed from its own callback is still running.
  std::vector<std::unique_ptr<Proxy>> retired_;
  // The proxy whose observer callback is running, to tell an observer removing itself.
  // shortcut: set across suspensions, so another task removing the same observer meanwhile is read as
  // self-removal and skips the cancel; the proxy still ends after its callback. Upgrade if that matters.
  Proxy* running_proxy_ = nullptr;
  bool started_ = false;
  // Ids of frames already pushed once, bounded so long sessions don't grow it forever.
  std::unordered_set<uint64_t> frames_pushed_;
  std::deque<uint64_t> frames_pushed_order_;
};

}  // namespace pipecat
