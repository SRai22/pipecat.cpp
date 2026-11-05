#include "pipecat/bus/bus.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

const char* to_string(JobStatus status) {
  switch (status) {
    case JobStatus::Completed: return "completed";
    case JobStatus::Cancelled: return "cancelled";
    case JobStatus::Failed: return "failed";
    default: return "error";
  }
}

Awaitable<void> WorkerBus::start() {
  if (running_) co_return;
  running_ = true;
  for (auto& [_, sub] : subscriptions_) start_dispatch_tasks(*sub);
}

Awaitable<void> WorkerBus::stop() {
  if (!running_) co_return;
  running_ = false;
  for (auto& [_, sub] : subscriptions_) {
    if (sub->router_task) co_await cancel_task(std::exchange(sub->router_task, nullptr));
    if (sub->data_task) co_await cancel_task(std::exchange(sub->data_task, nullptr));
  }
}

Awaitable<void> WorkerBus::subscribe(BusSubscriber& subscriber) {
  if (subscriptions_.contains(subscriber.subscriber_name())) co_return;
  auto sub = std::make_unique<Subscription>();
  sub->subscriber = &subscriber;
  if (running_) start_dispatch_tasks(*sub);
  subscriptions_[subscriber.subscriber_name()] = std::move(sub);
}

Awaitable<void> WorkerBus::unsubscribe(BusSubscriber& subscriber) {
  auto it = subscriptions_.find(subscriber.subscriber_name());
  if (it == subscriptions_.end()) co_return;
  auto sub = std::move(it->second);
  subscriptions_.erase(it);
  if (sub->router_task) co_await cancel_task(sub->router_task);
  if (sub->data_task) co_await cancel_task(sub->data_task);
}

Awaitable<void> WorkerBus::send(BusMessagePtr message) {
  if (message->is_local()) {
    on_message_received(message);
    co_return;
  }
  co_await publish(std::move(message));
}

void WorkerBus::on_message_received(const BusMessagePtr& message) {
  for (auto& [_, sub] : subscriptions_) {
    if (message->is_system()) {
      sub->system_queue.put_nowait(message);
    } else {
      sub->data_queue.put_nowait(message);
    }
  }
}

void WorkerBus::start_dispatch_tasks(Subscription& sub) {
  const auto& n = sub.subscriber->subscriber_name();
  sub.router_task = create_task(router_task(&sub), "bus_router_" + n);
  sub.data_task = create_task(data_dispatch_task(&sub), "bus_data_" + n);
}

Awaitable<void> WorkerBus::deliver(Subscription* sub, BusMessagePtr message) {
  if (!sub->subscriber->accepts_bus_message(message)) co_return;
  // A subscriber exception must not end the dispatch task, or the subscriber
  // would silently stop receiving messages, cancel included.
  std::exception_ptr error;
  try {
    co_await sub->subscriber->on_bus_message(message);
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    logger::error("{}: subscriber '{}' raised handling {}: {}", name(), sub->subscriber->subscriber_name(),
                  message->type_name(), exception_message(error));
  }
}

Awaitable<void> WorkerBus::router_task(Subscription* sub) {
  while (true) co_await deliver(sub, co_await sub->system_queue.get());
}

Awaitable<void> WorkerBus::data_dispatch_task(Subscription* sub) {
  while (true) co_await deliver(sub, co_await sub->data_queue.get());
}

}  // namespace pipecat
