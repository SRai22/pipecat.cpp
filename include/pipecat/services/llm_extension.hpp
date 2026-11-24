// Base class for LLM extensions: pluggable behavior of an LLM service.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/adapters/llm/schemas/tools_schema.hpp"
#include "pipecat/frames/frames.hpp"
#include "pipecat/observers/base_observer.hpp"
#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class LLMService;

/// What an extension is told about a tool registered with the service.
struct RegisteredTool {
  bool cancel_on_interruption = true;
  bool cancellable_by_llm = false;
};

/// A pluggable feature of an `LLMService`. It can add to the service's system instruction, watch the
/// frames the service processes, filter what the service pushes, and push frames of its own.
///
/// Extensions wrap the service like middleware, as the layers of an onion with the service at the
/// centre. `order()` places an extension: a lower order sits closer to the service. An incoming frame
/// goes through the layers from the outside in, an outgoing one from the inside out. With extensions
/// A, B and C, A closest:
///
///     incoming:  C.process_frame, B.process_frame, A.process_frame, the service
///     outgoing:  the service, A.filter_push_frame, B.filter_push_frame, C.filter_push_frame
///
/// To an extension, everything inside its layer is "the service". A service holds one extension of
/// each class. Extensions are attached with `LLMService::add_extension()` or by an
/// `LLMUpdateSettingsFrame` listing factories in `extensions`.
class LLMExtension {
 public:
  virtual ~LLMExtension() = default;

  /// Where the extension sits among the layers; lower is closer to the service. Instructions compose
  /// lowest first. Among equal orders, the one attached earlier sits closer.
  int order() const { return order_; }

  /// Standing instructions composed onto the service's system instruction, after the application's
  /// prompt, each time the service composes it.
  virtual std::optional<std::string> system_instruction() const { return std::nullopt; }

  /// Tools the extension adds to every inference, each with its handler. Called before each inference
  /// with the registered tools (by name); a tool no longer returned is withdrawn, and a name a
  /// registered tool already has is left to it. Call `system_instruction()` after this.
  virtual std::vector<FunctionSchema> builtin_tools(const std::map<std::string, RegisteredTool>& registered) {
    return {};
  }

  /// Watches an incoming frame before the service handles it. What this provokes reaches
  /// `filter_push_frame` after it returns.
  virtual Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) { co_return; }

  /// Filters a frame pushed from inside this extension's layer. Returns the frames to push on in its
  /// place, in the same direction: `{frame}` to pass it, none to hold or drop it, more to add some.
  virtual Awaitable<std::vector<FramePtr>> filter_push_frame(FramePtr frame, FrameDirection direction) {
    co_return std::vector<FramePtr>{std::move(frame)};
  }

  /// The service the extension is attached to; null before.
  LLMService* service() const { return service_; }

 protected:
  /// Pushes a frame of the extension's own: through the `filter_push_frame` of every extension
  /// farther from the service than this one, then out of the service.
  Awaitable<void> push_frame(FramePtr frame, FrameDirection direction = FrameDirection::Downstream) {
    if (push_) co_await push_(std::move(frame), direction);
  }

  /// Like `push_frame`, upstream and downstream, as `FrameProcessor::broadcast_frame` does.
  template <typename T, typename... Args>
  Awaitable<void> broadcast_frame(Args... args) {
    auto down = std::make_shared<T>(args...);
    auto up = std::make_shared<T>(args...);
    down->broadcast_sibling_id = up->id;
    up->broadcast_sibling_id = down->id;
    co_await push_frame(down, FrameDirection::Downstream);
    co_await push_frame(up, FrameDirection::Upstream);
  }

  int order_ = 0;

 private:
  friend class LLMService;
  LLMService* service_ = nullptr;
  std::function<Awaitable<void>(FramePtr, FrameDirection)> push_;
};

}  // namespace pipecat
