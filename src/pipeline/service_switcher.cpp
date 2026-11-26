#include "pipecat/pipeline/service_switcher.hpp"

#include <algorithm>
#include <stdexcept>

#include "pipecat/processors/filters/function_filter.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

//
// Strategies
//

ServiceSwitcherStrategy::ServiceSwitcherStrategy(std::vector<FrameProcessorPtr> services, const char* type_name)
    : BaseObject(default_object_name(type_name)), services_(std::move(services)) {
  if (services_.empty()) throw std::invalid_argument("ServiceSwitcherStrategy needs at least one service");
  active_ = services_.front().get();
  register_event_handler("on_service_switched");
}

Awaitable<FrameProcessor*> ServiceSwitcherStrategy::handle_frame(const FramePtr&, FrameDirection) { co_return nullptr; }

Awaitable<FrameProcessor*> ServiceSwitcherStrategy::handle_error(const ErrorFrame&) { co_return nullptr; }

Awaitable<FrameProcessor*> ServiceSwitcherStrategy::set_active_if_available(FrameProcessor* service) {
  auto it = std::ranges::find_if(services_, [&](const FrameProcessorPtr& s) { return s.get() == service; });
  if (it == services_.end()) {
    logger::debug("{}: ignoring a switch to a service that is not managed here", name());
    co_return nullptr;
  }
  if (!service->is_usable()) {
    logger::debug("{}: not switching to {}: it is no longer usable", name(), service->name());
    co_return nullptr;
  }
  active_ = service;
  auto request = std::make_shared<ServiceSwitcherRequestMetadataFrame>();
  request->service = service;
  co_await service->queue_frame(request);
  co_await call_event_handler("on_service_switched", service);
  co_return service;
}

Awaitable<FrameProcessor*> ServiceSwitcherStrategyManual::handle_frame(const FramePtr& frame, FrameDirection) {
  auto* manual = frame_cast<ManuallySwitchServiceFrame>(frame);
  if (!manual) co_return nullptr;
  // By id, not lock(): a managed service is alive (the switcher holds it) even if no shared_ptr owns it.
  auto it = std::ranges::find_if(services(), [&](const FrameProcessorPtr& s) { return manual->service == s.get(); });
  co_return co_await set_active_if_available(it == services().end() ? nullptr : it->get());
}

Awaitable<FrameProcessor*> ServiceSwitcherStrategyFailover::handle_error(const ErrorFrame& error) {
  auto failed = error.processor.lock();
  if (!failed || failed->is_usable()) co_return nullptr;
  auto& all = services();
  auto active = std::ranges::find_if(all, [&](const FrameProcessorPtr& s) { return s.get() == active_service(); });
  size_t start = active == all.end() ? 0 : static_cast<size_t>(active - all.begin());
  for (size_t i = 1; i < all.size(); ++i) {
    auto& candidate = all[(start + i) % all.size()];
    if (!candidate->is_usable()) continue;
    logger::warning("{}: {} is no longer usable, switching to {}", name(), failed->name(), candidate->name());
    co_return co_await set_active_if_available(candidate.get());
  }
  logger::error("{}: {} is no longer usable and no other service is available", name(), failed->name());
  co_return nullptr;
}

//
// ServiceSwitcher
//

std::vector<std::vector<FrameProcessorPtr>> ServiceSwitcher::make_branches(
    const std::vector<FrameProcessorPtr>& services, const std::shared_ptr<ServiceSwitcherStrategy>& strategy) {
  std::vector<std::vector<FrameProcessorPtr>> branches;
  for (auto& service : services) {
    FrameProcessor* raw = service.get();
    // Layout: filter, service, filter. System frames are filtered too, and the filters are quick, so
    // they run in direct mode instead of getting tasks of their own.
    auto gate = [raw, strategy](const FramePtr&) -> Awaitable<bool> { co_return raw == strategy->active_service(); };
    FrameProcessorOptions down_options;
    down_options.enable_direct_mode = true;
    FrameProcessorOptions up_options;
    up_options.enable_direct_mode = true;
    auto down = std::make_shared<FunctionFilter>(gate, FrameDirection::Downstream, true, std::move(down_options));
    auto up = std::make_shared<FunctionFilter>(gate, FrameDirection::Upstream, true, std::move(up_options));
    std::vector<FrameProcessorPtr> branch;
    branch.push_back(down);
    branch.push_back(service);
    branch.push_back(up);
    branches.push_back(std::move(branch));
  }
  return branches;
}

namespace {

std::shared_ptr<ServiceSwitcherStrategy> make_strategy(const std::vector<FrameProcessorPtr>& services,
                                                       const ServiceSwitcher::StrategyFactory& factory) {
  if (!factory) return std::make_shared<ServiceSwitcherStrategyManual>(services);
  auto strategy = factory(services);
  if (!strategy) throw std::invalid_argument("the ServiceSwitcher strategy factory returned no strategy");
  return strategy;
}

}  // namespace

ServiceSwitcher::ServiceSwitcher(std::vector<FrameProcessorPtr> services, StrategyFactory strategy_factory)
    : ServiceSwitcher(services, make_strategy(services, strategy_factory)) {}

ServiceSwitcher::ServiceSwitcher(std::vector<FrameProcessorPtr> services, std::shared_ptr<ServiceSwitcherStrategy> strategy)
    : ParallelPipeline(make_branches(services, strategy)), services_(services), strategy_(std::move(strategy)) {
  // The aggregate changes when a member's does. Handlers run after the member's flag is set, so is_usable() is current.
  for (auto& service : services_) {
    // A handler copied by a member's event dispatch can outlive the switcher; `alive` tells it so.
    auto id = service->add_event_handler("on_usable_changed", [this, alive = std::weak_ptr<void>(alive_)](bool) -> Awaitable<void> {
      if (alive.expired()) co_return;
      bool now = is_usable();
      if (now == last_usable_) co_return;
      last_usable_ = now;
      co_await call_event_handler("on_usable_changed", now);
    });
    usable_handlers_.emplace_back(service.get(), id);
  }
  last_usable_ = is_usable();  // members may already be unusable
}

ServiceSwitcher::~ServiceSwitcher() {
  alive_.reset();
  for (auto& [service, id] : usable_handlers_) service->remove_event_handler("on_usable_changed", id);
}

bool ServiceSwitcher::is_usable() const {
  return std::ranges::any_of(services_, [](const FrameProcessorPtr& s) { return s->is_usable(); });
}

Awaitable<void> ServiceSwitcher::set_usable(bool) {
  logger::debug("{}: usability follows the services and cannot be set", name());
  co_return;
}

Awaitable<void> ServiceSwitcher::push_frame(FramePtr frame, FrameDirection direction) {
  // A metadata request is consumed once the service it targets (the active one) has handled it.
  if (auto* request = frame_cast<ServiceSwitcherRequestMetadataFrame>(frame)) {
    if (request->service == strategy_->active_service()) co_return;
  }

  // Metadata leaves from the active service's branch only: not the copies of another service's handed to the
  // inactive members, nor what those publish themselves (every service does on StartFrame).
  if (auto* metadata = frame_cast<ServiceMetadataFrame>(frame)) {
    if (std::ranges::find(inactive_service_metadata_, frame->id) != inactive_service_metadata_.end()) co_return;
    bool inactive_member = std::ranges::any_of(services_, [&](const FrameProcessorPtr& s) {
      return s.get() != strategy_->active_service() && metadata->service_name == s->name();
    });
    if (inactive_member) co_return;
  }

  // The settings copies handed to inactive services have been delivered; only the active branch's
  // frame travels on.
  if (is<ServiceUpdateSettingsFrame>(frame)) {
    if (std::ranges::find(inactive_service_updates_, frame->id) != inactive_service_updates_.end()) co_return;
  }

  // A member's non-fatal error is the switcher's to judge; errors from other processors pass by.
  if (auto* error = frame_cast<ErrorFrame>(frame); error && !error->fatal && error->processor) {
    auto member = std::ranges::find_if(services_, [&](const FrameProcessorPtr& s) { return error->processor == s.get(); });
    if (member != services_.end()) {
      if (member->get() != strategy_->active_service()) co_return;
      if (co_await strategy_->handle_error(*error)) co_return;
      if (!(*member)->is_usable()) {
        co_await push_error(error->error, error->exception, false, ErrorCategory::Unknown);
        co_return;
      }
    }
  }

  co_await ParallelPipeline::push_frame(std::move(frame), direction);
}

Awaitable<void> ServiceSwitcher::process_frame(FramePtr frame, FrameDirection direction) {
  if (is<ServiceSwitcherFrame>(frame)) {
    auto* switched = co_await strategy_->handle_frame(frame, direction);
    // A frame that did not switch anything keeps going (it may be meant for another switcher); one
    // that did is swallowed.
    if (!switched) co_await ParallelPipeline::process_frame(frame, direction);
    co_return;
  }

  co_await ParallelPipeline::process_frame(frame, direction);
  if (auto* update = frame_cast<ServiceUpdateSettingsFrame>(frame)) co_await update_inactive_services(*update, direction);
  if (frame_cast<ServiceMetadataFrame>(frame)) co_await share_metadata(*frame, direction);
}

Awaitable<void> ServiceSwitcher::share_metadata(const Frame& frame, FrameDirection direction) {
  // Metadata from outside: a member that reads another service's has it when it becomes active.
  for (auto& service : services_) {
    if (service.get() == strategy_->active_service()) continue;
    auto copy = frame.clone();
    copy->renew_identity();
    inactive_service_metadata_.push_back(copy->id);
    if (inactive_service_metadata_.size() > 64) inactive_service_metadata_.pop_front();
    co_await service->queue_frame(copy, direction);
  }
}

Awaitable<void> ServiceSwitcher::update_inactive_services(const ServiceUpdateSettingsFrame& frame,
                                                          FrameDirection direction) {
  for (auto* service : inactive_update_targets(frame)) {
    // A copy carries the same update under an id of its own, which is how push_frame tells it from
    // the active service's.
    auto copy = frame.clone();
    copy->renew_identity();
    inactive_service_updates_.push_back(copy->id);
    if (inactive_service_updates_.size() > 64) inactive_service_updates_.pop_front();
    co_await service->queue_frame(copy, direction);
  }
}

std::vector<FrameProcessor*> ServiceSwitcher::inactive_update_targets(const ServiceUpdateSettingsFrame& frame) const {
  std::vector<FrameProcessor*> inactive;
  for (auto& s : services_)
    if (s.get() != strategy_->active_service()) inactive.push_back(s.get());

  // An addressed update goes to its service alone, active or not. One addressed elsewhere in the
  // pipeline is left for the switcher that manages it.
  if (frame.service) {
    auto it = std::ranges::find_if(inactive, [&](FrameProcessor* s) { return frame.service == s; });
    if (it != inactive.end()) return {*it};
    return {};
  }

  // Any other update crosses to the inactive services only if it opts in, since settings values are
  // often specific to one provider.
  return frame.reach_inactive_services ? inactive : std::vector<FrameProcessor*>{};
}

}  // namespace pipecat
