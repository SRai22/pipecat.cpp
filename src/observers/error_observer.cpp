#include "pipecat/observers/error_observer.hpp"

#include <chrono>
#include <typeinfo>

#include "pipecat/processors/frame_processor.hpp"

#if defined(__GNUG__)
#include <cxxabi.h>

#include <cstdlib>
#endif

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

double system_seconds() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// The exception's class name without namespaces, as Python's `type(e).__name__`.
std::string exception_type_name(std::exception_ptr e) {
  std::string name;
  try {
    std::rethrow_exception(e);
  } catch (const std::exception& ex) {
    name = typeid(ex).name();
#if defined(__GNUG__)
    int status = 0;
    if (char* demangled = abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status); status == 0 && demangled) {
      name = demangled;
      std::free(demangled);
    }
#endif
  } catch (...) {
    return "unknown";
  }
  for (const char* prefix : {"class ", "struct "})
    if (name.starts_with(prefix)) name.erase(0, std::string(prefix).size());
  if (auto colons = name.rfind("::"); colons != std::string::npos) name.erase(0, colons + 2);
  return name;
}

}  // namespace

ErrorObserver::ErrorObserver(std::function<double()> time_source)
    : BaseObserver(default_object_name("ErrorObserver"), false),
      now_(time_source ? std::move(time_source) : system_seconds) {
  register_event_handler("on_error");
}

Awaitable<void> ErrorObserver::on_push_frame(const FramePushed& data) {
  auto* frame = frame_cast<ErrorFrame>(data.frame);
  if (!frame) co_return;
  // An error assembled by hand rather than reported through `push_error` arrives without the processor and
  // category that method settles: attribute it to the processor pushing it, with an unknown cause.
  std::shared_ptr<FrameProcessor> owner = frame->processor.lock();
  const FrameProcessor* processor = owner ? owner.get() : data.source;
  ErrorEvent event;
  event.message = frame->error;
  event.category = frame->category.value_or(ErrorCategory::Unknown);
  if (frame->exception) event.exception_type = exception_type_name(frame->exception);
  event.processor = frame->processor ? frame->processor.name() : (processor ? processor->name() : std::string());
  event.processor_usable = processor ? processor->is_usable() : true;
  event.timestamp = now_();
  co_await call_event_handler("on_error", std::move(event));
}

}  // namespace pipecat
