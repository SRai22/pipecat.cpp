// Minimal leveled logger, the counterpart of loguru's `logger` in Python pipecat.
#pragma once

#include <format>
#include <functional>
#include <string>
#include <string_view>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE::logger {

enum class Level { Trace = 0, Debug, Info, Warning, Error, Off };

/// Receives every message that passes the level, in place of the default stderr line. Messages carry no
/// timestamp or level prefix: the sink adds its own.
using Sink = std::function<void(Level level, std::string_view message)>;

/// Thread-safe; may be called while other threads log.
void set_level(Level level);
Level level();

/// Sends messages to `sink` instead of stderr; an empty sink restores stderr. Messages reach the sink one at a
/// time, from whichever thread logged them, so it should be quick. Once `set_sink` returns, the previous sink is
/// not running and is never called again, so a host can clear its sink before destroying what it captures.
/// A message the sink logs itself goes to stderr instead of back into the sink. The message is valid only during
/// the call. A sink that throws loses that message; a sink must not call `set_sink`.
void set_sink(Sink sink);

/// Writes a message to the sink (or stderr) whatever the level; the level functions below check it first.
void write(Level level, std::string_view message);

template <typename... Args>
void trace(std::format_string<Args...> fmt, Args&&... args) {
  if (level() <= Level::Trace) write(Level::Trace, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void debug(std::format_string<Args...> fmt, Args&&... args) {
  if (level() <= Level::Debug) write(Level::Debug, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void info(std::format_string<Args...> fmt, Args&&... args) {
  if (level() <= Level::Info) write(Level::Info, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void warning(std::format_string<Args...> fmt, Args&&... args) {
  if (level() <= Level::Warning) write(Level::Warning, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void error(std::format_string<Args...> fmt, Args&&... args) {
  if (level() <= Level::Error) write(Level::Error, std::format(fmt, std::forward<Args>(args)...));
}

}  // namespace pipecat::logger
