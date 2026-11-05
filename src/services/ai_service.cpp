#include "pipecat/services/ai_service.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

AIService::AIService(json::object settings, Options options, const char* type_name)
    : FrameProcessor(std::move(options), type_name), settings_(std::move(settings)) {
  set_model_name(model_name());
}

std::string AIService::setting_string(std::string_view key, const std::string& fallback) const {
  auto* v = settings_.if_contains(key);
  return v && v->is_string() ? std::string(v->as_string()) : fallback;
}

std::optional<std::string> AIService::model_name() const {
  auto* v = settings_.if_contains("model");
  if (v && v->is_string()) return std::string(v->as_string());
  return std::nullopt;
}

Awaitable<json::object> AIService::update_settings(json::object delta) {
  json::object changed;
  for (auto& [k, v] : delta) {
    auto* old = settings_.if_contains(k);
    if (old && *old == v) continue;
    changed[k] = old ? *old : json::value(nullptr);
    settings_[k] = v;
  }
  if (changed.contains("model")) set_model_name(model_name());
  // New settings may be the fix for whatever made the service unusable.
  if (!changed.empty()) co_await set_usable(true);
  co_return changed;
}

Awaitable<void> AIService::push_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::push_frame(frame, direction);
  if (is<StartFrame>(frame) && direction == FrameDirection::Downstream) {
    if (auto metadata = service_metadata_frame()) {
      co_await broadcast_frame([&]() -> FramePtr {
        auto copy = metadata->clone();
        copy->renew_identity();
        return copy;
      });
    }
  }
}

Awaitable<void> AIService::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  std::exception_ptr error;
  try {
    if (auto s = frame_ptr_cast<StartFrame>(frame)) {
      co_await start(s);
    } else if (auto e = frame_ptr_cast<EndFrame>(frame)) {
      co_await stop(e);
    } else if (auto c = frame_ptr_cast<CancelFrame>(frame)) {
      co_await cancel(c);
    } else if (is_own_settings_frame(frame)) {
      auto* s = frame_cast<ServiceUpdateSettingsFrame>(frame);
      if (!s->service || s->service == this) co_await update_settings(s->settings);
    } else if (is<ServiceSwitcherRequestMetadataFrame>(frame)) {
      // A ServiceSwitcher asks the service it just activated to publish its metadata again, so what
      // is downstream describes the service now in use.
      if (auto metadata = service_metadata_frame()) {
        co_await broadcast_frame([&]() -> FramePtr {
          auto copy = metadata->clone();
          copy->renew_identity();
          return copy;
        });
      }
    }
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await push_error(std::string("Error in ") + frame->type_name() + " lifecycle: " + exception_message(error),
                        error);
  }
}

}  // namespace pipecat
