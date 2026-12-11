#include "pipecat/utils/logger.hpp"

#include <atomic>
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

std::atomic<Level> g_level{initial_level()};
std::mutex g_mutex;  // Serializes output, and guards g_sink
Sink g_sink;
thread_local bool t_in_sink = false;  // A sink that logs writes to stderr instead of deadlocking on g_mutex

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

void write_stderr(Level level, std::string_view message) {
  auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
  std::fprintf(stderr, "%s | %-7s | %.*s\n", std::format("{:%H:%M:%S}", now).c_str(), level_name(level),
               static_cast<int>(message.size()), message.data());
}

}  // namespace

void set_level(Level level) { g_level.store(level, std::memory_order_relaxed); }
Level level() { return g_level.load(std::memory_order_relaxed); }

void set_sink(Sink sink) {
  std::lock_guard lock(g_mutex);  // Waits for a message in progress, so the old sink is done when this returns
  g_sink = std::move(sink);
}

void write(Level level, std::string_view message) {
  if (t_in_sink) {
    write_stderr(level, message);
    return;
  }
  std::lock_guard lock(g_mutex);
  if (!g_sink) {
    write_stderr(level, message);
    return;
  }
  t_in_sink = true;
  try {
    g_sink(level, message);
  } catch (...) {
    // A failing sink must not take down the code that logged
  }
  t_in_sink = false;
}

}  // namespace pipecat::logger
