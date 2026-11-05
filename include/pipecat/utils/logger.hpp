// Minimal leveled logger, the counterpart of loguru's `logger` in Python pipecat.
#pragma once

#include <format>
#include <string>
#include <string_view>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE::logger {

enum class Level { Trace = 0, Debug, Info, Warning, Error, Off };

void set_level(Level level);
Level level();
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
