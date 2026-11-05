// Pipeline clocks.
#pragma once

#include <chrono>
#include <cstdint>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class BaseClock {
 public:
  virtual ~BaseClock() = default;
  /// Nanoseconds since the clock started.
  virtual int64_t get_time() const = 0;
  virtual void start() = 0;
};

/// Monotonic clock measuring time since `start()`.
class SystemClock : public BaseClock {
 public:
  int64_t get_time() const override {
    if (!started_) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count();
  }
  void start() override {
    start_ = std::chrono::steady_clock::now();
    started_ = true;
  }

 private:
  std::chrono::steady_clock::time_point start_{};
  bool started_ = false;
};

/// Monotonic time in nanoseconds (time.monotonic_ns()).
inline int64_t monotonic_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace pipecat
