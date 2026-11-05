// Tracks which workers are ready, locally and on other runners.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

struct WorkerReadyData {
  std::string worker_name;
  std::string runner;
};

struct WorkerErrorData {
  std::string worker_name;
  std::string error;
};

using WatchHandler = std::function<Awaitable<void>(const WorkerReadyData&)>;

/// Owned by a runner and shared with its workers. Each worker name is
/// registered once; `watch()` notifies a handler when a named worker
/// registers (immediately if it already has).
class WorkerRegistry {
 public:
  explicit WorkerRegistry(std::string runner_name) : runner_name_(std::move(runner_name)) {}

  const std::string& runner_name() const { return runner_name_; }
  std::vector<std::string> local_workers() const;
  std::vector<std::string> remote_workers() const;
  std::optional<WorkerReadyData> get(const std::string& worker_name) const;
  bool contains(const std::string& worker_name) const { return get(worker_name).has_value(); }

  /// `key` identifies the handler, so watching twice with the same key is a no-op.
  Awaitable<void> watch(const std::string& worker_name, const std::string& key, WatchHandler handler);
  /// Returns false if the worker was already registered.
  Awaitable<bool> register_worker(WorkerReadyData data);

 private:
  std::string runner_name_;
  std::map<std::string, WorkerReadyData> local_;
  std::map<std::string, std::map<std::string, WorkerReadyData>> remote_;
  std::map<std::string, std::vector<std::pair<std::string, WatchHandler>>> watches_;
};

}  // namespace pipecat
