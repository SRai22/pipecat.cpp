// Pub/sub message bus connecting workers.
#pragma once

#include <map>
#include <memory>
#include <string>

#include "pipecat/bus/messages.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Receives messages from a WorkerBus.
class BusSubscriber {
 public:
  virtual ~BusSubscriber() = default;
  /// Unique name identifying this subscriber on the bus.
  virtual const std::string& subscriber_name() const = 0;
  /// Whether this subscriber should be handed `message`.
  virtual bool accepts_bus_message(const BusMessagePtr& message) { return true; }
  virtual Awaitable<void> on_bus_message(BusMessagePtr message) = 0;
};

/// Abstract pub/sub bus. Each subscriber receives every message through its
/// own queue; system messages are delivered ahead of data messages, which a
/// second task delivers in order.
class WorkerBus : public BaseObject {
 public:
  explicit WorkerBus(std::string name) : BaseObject(std::move(name)) {}

  virtual Awaitable<void> start();
  virtual Awaitable<void> stop();
  Awaitable<void> subscribe(BusSubscriber& subscriber);
  Awaitable<void> unsubscribe(BusSubscriber& subscriber);

  /// Delivers local-only messages directly and publishes the rest.
  Awaitable<void> send(BusMessagePtr message);

  /// Hands a message received from the transport to every subscriber.
  void on_message_received(const BusMessagePtr& message);

 protected:
  virtual Awaitable<void> publish(BusMessagePtr message) = 0;

 private:
  struct Subscription {
    BusSubscriber* subscriber;
    Queue<BusMessagePtr> system_queue;
    Queue<BusMessagePtr> data_queue;
    Task router_task;
    Task data_task;
  };

  void start_dispatch_tasks(Subscription& sub);
  Awaitable<void> router_task(Subscription* sub);
  Awaitable<void> data_dispatch_task(Subscription* sub);
  Awaitable<void> deliver(Subscription* sub, BusMessagePtr message);

  std::map<std::string, std::unique_ptr<Subscription>> subscriptions_;
  bool running_ = false;
};

/// In-process bus backed by queues.
class AsyncQueueBus : public WorkerBus {
 public:
  AsyncQueueBus() : WorkerBus(default_object_name("AsyncQueueBus")) {}

 protected:
  Awaitable<void> publish(BusMessagePtr message) override {
    on_message_received(message);
    co_return;
  }
};

}  // namespace pipecat
