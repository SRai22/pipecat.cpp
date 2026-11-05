// Base class for AI services.
#pragma once

#include <boost/json.hpp>

#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Common service plumbing: settings, lifecycle hooks and metadata.
///
/// Settings are a JSON object (`model`, `voice`, `language`, provider
/// options...). They change at runtime through the service's
/// `ServiceUpdateSettingsFrame` subtype, which calls `update_settings()`.
class AIService : public FrameProcessor {
 public:
  AIService(boost::json::object settings, Options options, const char* type_name);

  const boost::json::object& settings() const { return settings_; }
  /// A settings value as a string, or `fallback`.
  std::string setting_string(std::string_view key, const std::string& fallback = {}) const;
  std::optional<std::string> model_name() const;

  bool can_generate_metrics() const override { return true; }

  /// The metadata frame broadcast once the service starts, or nullptr.
  virtual std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() { return nullptr; }

  virtual Awaitable<void> start(std::shared_ptr<StartFrame> frame) { co_return; }
  virtual Awaitable<void> stop(std::shared_ptr<EndFrame> frame) { co_return; }
  virtual Awaitable<void> cancel(std::shared_ptr<CancelFrame> frame) { co_return; }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) override;

 protected:
  /// Applies a settings delta. Returns the changed keys with their old values.
  virtual Awaitable<boost::json::object> update_settings(boost::json::object delta);
  /// Whether `frame` is the settings frame type this service applies.
  virtual bool is_own_settings_frame(const FramePtr& frame) const { return false; }

  boost::json::object settings_;
};

}  // namespace pipecat
