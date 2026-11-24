// Observer reporting the failures a pipeline runs into.
#pragma once

#include <functional>
#include <optional>
#include <string>

#include "pipecat/observers/base_observer.hpp"
#include "pipecat/utils/errors.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// One failure, as the processor that raised it described it.
struct ErrorEvent {
  /// What went wrong, in the words of the processor that failed.
  std::string message;
  /// Why it failed, independent of the provider that failed.
  ErrorCategory category = ErrorCategory::Unknown;
  /// The name of the exception type behind the failure, where one caused it.
  std::optional<std::string> exception_type;
  /// The name of the processor that raised the error.
  std::string processor;
  /// Whether that processor can still do its job.
  bool processor_usable = true;
  /// Unix timestamp of the failure, in seconds.
  double timestamp = 0;
};

/// Reports each error a pipeline raises, once, where it is raised. Errors travel upstream and a processor
/// that answers for one itself (a service switcher failing over, say) stops it there; this observer reads
/// each at its origin, so recovered failures are reported as well as the ones that surfaced.
///
/// Events: on_error(ErrorEvent)
class ErrorObserver : public BaseObserver {
 public:
  /// `time_source` reads the current time in seconds; a test can supply one to place failures.
  explicit ErrorObserver(std::function<double()> time_source = {});

  Awaitable<void> on_push_frame(const FramePushed& data) override;

 private:
  std::function<double()> now_;
};

}  // namespace pipecat
