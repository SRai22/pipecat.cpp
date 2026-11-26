// Routes frames to one of several services, chosen at runtime.
#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include "pipecat/pipeline/parallel_pipeline.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Decides which service of a `ServiceSwitcher` is active.
///
/// Events: on_service_switched(FrameProcessor*), fired with the newly active service.
class ServiceSwitcherStrategy : public BaseObject {
 public:
  /// The first service starts active. Throws std::invalid_argument without services.
  explicit ServiceSwitcherStrategy(std::vector<FrameProcessorPtr> services,
                                   const char* type_name = "ServiceSwitcherStrategy");

  const std::vector<FrameProcessorPtr>& services() const { return services_; }
  FrameProcessor* active_service() const { return active_; }

  /// Handles a frame that controls switching. Returns the newly active service if it switched, else
  /// nullptr. The base class never switches.
  virtual Awaitable<FrameProcessor*> handle_frame(const FramePtr& frame, FrameDirection direction);
  /// Reacts to a non-fatal error from the active service. Returns the newly active service if it
  /// switched, else nullptr. The base class never switches.
  virtual Awaitable<FrameProcessor*> handle_error(const ErrorFrame& error);

 protected:
  /// Makes `service` active if it is one of ours and usable, asks it to publish its metadata, and fires
  /// on_service_switched. A service that is not ours is ignored (the request may be meant for
  /// another switcher), and so is one that is no longer usable.
  Awaitable<FrameProcessor*> set_active_if_available(FrameProcessor* service);

 private:
  std::vector<FrameProcessorPtr> services_;
  FrameProcessor* active_;
};

/// Switches when told to with a `ManuallySwitchServiceFrame`.
class ServiceSwitcherStrategyManual : public ServiceSwitcherStrategy {
 public:
  explicit ServiceSwitcherStrategyManual(std::vector<FrameProcessorPtr> services)
      : ServiceSwitcherStrategy(std::move(services), "ServiceSwitcherStrategyManual") {}

  Awaitable<FrameProcessor*> handle_frame(const FramePtr& frame, FrameDirection direction) override;
};

/// Switches to the next usable service when the active one becomes unusable (a permanent error, or a
/// connection that gave up reconnecting). The services are tried in order after the active one,
/// wrapping around. Also reacts to `ManuallySwitchServiceFrame` like the manual strategy.
class ServiceSwitcherStrategyFailover : public ServiceSwitcherStrategyManual {
 public:
  explicit ServiceSwitcherStrategyFailover(std::vector<FrameProcessorPtr> services)
      : ServiceSwitcherStrategyManual(std::move(services)) {}

  Awaitable<FrameProcessor*> handle_error(const ErrorFrame& error) override;
};

/// A parallel pipeline that routes frames to one active service at a time.
///
/// Each service sits between two filters that gate the frames by whether it is the active one.
/// Only `StartFrame`, `EndFrame` and `CancelFrame` reach every service; every other frame, system
/// frames included, goes to the active service alone. A `ServiceSwitcherFrame` is handed to the
/// strategy first and swallowed when it switches.
///
/// `ServiceUpdateSettingsFrame` is the exception to the gating. One addressed to a member service
/// (its `service`) reaches it whether or not it is active, and one marked `reach_inactive_services`
/// reaches every member, so whichever service becomes active later is already configured. Any other
/// settings update applies to the active service alone. The copies handed to inactive services do
/// not travel on, so the rest of the pipeline sees the update once, on the active branch.
///
/// A non-fatal `ErrorFrame` from an inactive service is dropped. One from the active service goes to the
/// strategy; if it switched, the error is dropped. If it did not and the service is unusable, the switcher
/// reports the failure itself, so a worker judges the switcher (usable while any member is) rather than
/// the member. Any other error travels on.
///
/// Metadata from a service outside the switcher reaches every member and travels on once, from the active one.
/// Of the members' own `ServiceMetadataFrame`s only the active service's leaves the switcher, and a
/// `ServiceSwitcherRequestMetadataFrame` aimed at the active service is consumed.
class ServiceSwitcher : public ParallelPipeline {
 public:
  using StrategyFactory = std::function<std::shared_ptr<ServiceSwitcherStrategy>(std::vector<FrameProcessorPtr>)>;

  /// `strategy_factory` builds the strategy; the manual one is used when it is empty.
  explicit ServiceSwitcher(std::vector<FrameProcessorPtr> services, StrategyFactory strategy_factory = nullptr);

  ~ServiceSwitcher() override;

  /// True while any member service is usable.
  bool is_usable() const override;
  /// A switcher is as usable as its members; this does nothing.
  Awaitable<void> set_usable(bool is_usable) override;

  ServiceSwitcherStrategy& strategy() const { return *strategy_; }
  const std::vector<FrameProcessorPtr>& services() const { return services_; }

  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;

 private:
  ServiceSwitcher(std::vector<FrameProcessorPtr> services, std::shared_ptr<ServiceSwitcherStrategy> strategy);

  static std::vector<std::vector<FrameProcessorPtr>> make_branches(const std::vector<FrameProcessorPtr>& services,
                                                                   const std::shared_ptr<ServiceSwitcherStrategy>& strategy);
  Awaitable<void> update_inactive_services(const ServiceUpdateSettingsFrame& frame, FrameDirection direction);
  Awaitable<void> share_metadata(const Frame& frame, FrameDirection direction);
  std::vector<FrameProcessor*> inactive_update_targets(const ServiceUpdateSettingsFrame& frame) const;

  std::vector<FrameProcessorPtr> services_;
  std::shared_ptr<ServiceSwitcherStrategy> strategy_;
  bool last_usable_ = true;
  std::shared_ptr<void> alive_ = std::make_shared<char>();
  std::vector<std::pair<FrameProcessor*, uint64_t>> usable_handlers_;
  /// Ids of the settings updates handed to inactive services, consumed again on their way out. A
  /// small ring is enough: an update crosses its service long before the ring wraps.
  std::deque<uint64_t> inactive_service_updates_;
  std::deque<uint64_t> inactive_service_metadata_;  ///< Ids of the metadata copies, consumed on their way out.
};

}  // namespace pipecat
