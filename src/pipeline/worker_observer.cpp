#include "pipecat/pipeline/worker_observer.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
constexpr size_t MAX_TRACKED_FRAMES = 10000;
}

WorkerObserver::WorkerObserver(std::vector<std::shared_ptr<BaseObserver>> observers)
    : BaseObserver(default_object_name("WorkerObserver")) {
  for (auto& o : observers) add_observer(std::move(o));
}

void WorkerObserver::add_observer(std::shared_ptr<BaseObserver> observer) {
  auto proxy = std::make_unique<Proxy>();
  proxy->observer = std::move(observer);
  if (started_) start_proxy(*proxy);
  proxies_.push_back(std::move(proxy));
}

Awaitable<void> WorkerObserver::remove_observer(const std::shared_ptr<BaseObserver>& observer) {
  for (auto it = proxies_.begin(); it != proxies_.end(); ++it) {
    if ((*it)->observer == observer) {
      auto proxy = std::move(*it);
      proxies_.erase(it);
      if (proxy->task) co_await cancel_task(proxy->task);
      co_return;
    }
  }
}

Awaitable<void> WorkerObserver::setup(TaskManager& task_manager) {
  co_await BaseObserver::setup(task_manager);
  for (auto& p : proxies_) co_await p->observer->setup(task_manager);
  started_ = true;
  for (auto& p : proxies_) start_proxy(*p);
}

Awaitable<void> WorkerObserver::cleanup() {
  co_await BaseObserver::cleanup();
  for (auto& p : proxies_) {
    if (p->task) co_await cancel_task(std::exchange(p->task, nullptr));
    co_await p->observer->cleanup();
  }
}

void WorkerObserver::start_proxy(Proxy& proxy) {
  proxy.task = create_task(proxy_task_handler(&proxy), "observer::" + proxy.observer->name());
}

Awaitable<void> WorkerObserver::proxy_task_handler(Proxy* proxy) {
  while (true) {
    auto item = co_await proxy->queue.get();
    std::exception_ptr error;
    try {
      if (std::holds_alternative<PipelineStarted>(item)) {
        co_await proxy->observer->on_pipeline_started();
      } else if (auto* pushed = std::get_if<FramePushed>(&item)) {
        co_await proxy->observer->on_push_frame(*pushed);
      } else if (auto* processed = std::get_if<FrameProcessed>(&item)) {
        co_await proxy->observer->on_process_frame(*processed);
      } else if (auto* setup = std::get_if<ProcessorSetUp>(&item)) {
        co_await proxy->observer->on_processor_setup(*setup);
      }
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      if (is_cancellation(error)) std::rethrow_exception(error);
      logger::error("{}: observer {} raised: {}", name(), proxy->observer->name(), exception_message(error));
    }
  }
}

void WorkerObserver::send_to_proxies(const Item& item) {
  for (auto& p : proxies_) p->queue.put_nowait(item);
}

Awaitable<void> WorkerObserver::on_pipeline_started() {
  send_to_proxies(PipelineStarted{});
  co_return;
}

Awaitable<void> WorkerObserver::on_process_frame(const FrameProcessed& data) {
  send_to_proxies(data);
  co_return;
}

Awaitable<void> WorkerObserver::on_push_frame(const FramePushed& data) {
  if (proxies_.empty()) co_return;
  FramePushed d = data;
  d.first_push = !frames_pushed_.contains(d.frame->id);
  if (d.first_push) {
    frames_pushed_.insert(d.frame->id);
    frames_pushed_order_.push_back(d.frame->id);
    if (frames_pushed_order_.size() > MAX_TRACKED_FRAMES) {
      frames_pushed_.erase(frames_pushed_order_.front());
      frames_pushed_order_.pop_front();
    }
  }
  for (auto& p : proxies_)
    if (d.first_push || p->observer->observe_every_push()) p->queue.put_nowait(d);
}

Awaitable<void> WorkerObserver::on_processor_setup(const ProcessorSetUp& data) {
  send_to_proxies(data);
  co_return;
}

}  // namespace pipecat
