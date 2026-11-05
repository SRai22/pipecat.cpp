#include "pipecat/utils/logger.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE::logger {

namespace {

Level initial_level() {
  const char* env = std::getenv("PIPECAT_LOG_LEVEL");
  if (!env) return Level::Info;
  std::string_view v(env);
  if (v == "TRACE") return Level::Trace;
  if (v == "DEBUG") return Level::Debug;
  if (v == "WARNING") return Level::Warning;
  if (v == "ERROR") return Level::Error;
  if (v == "OFF") return Level::Off;
  return Level::Info;
}

Level g_level = initial_level();
std::mutex g_mutex;

const char* level_name(Level l) {
  switch (l) {
    case Level::Trace: return "TRACE";
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO";
    case Level::Warning: return "WARNING";
    case Level::Error: return "ERROR";
    default: return "";
  }
}

}  // namespace

void set_level(Level level) { g_level = level; }
Level level() { return g_level; }

void write(Level level, std::string_view message) {
  auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
  std::lock_guard lock(g_mutex);
  std::fprintf(stderr, "%s | %-7s | %.*s\n", std::format("{:%H:%M:%S}", now).c_str(), level_name(level),
               static_cast<int>(message.size()), message.data());
}

}  // namespace pipecat::logger
