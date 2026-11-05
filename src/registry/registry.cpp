#include "pipecat/registry/registry.hpp"

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

std::vector<std::string> WorkerRegistry::local_workers() const {
  std::vector<std::string> out;
  for (auto& [n, _] : local_) out.push_back(n);
  return out;
}

std::vector<std::string> WorkerRegistry::remote_workers() const {
  std::vector<std::string> out;
  for (auto& [_, workers] : remote_)
    for (auto& [n, __] : workers) out.push_back(n);
  return out;
}

std::optional<WorkerReadyData> WorkerRegistry::get(const std::string& worker_name) const {
  if (auto it = local_.find(worker_name); it != local_.end()) return it->second;
  for (auto& [_, workers] : remote_)
    if (auto it = workers.find(worker_name); it != workers.end()) return it->second;
  return std::nullopt;
}

Awaitable<void> WorkerRegistry::watch(const std::string& worker_name, const std::string& key, WatchHandler handler) {
  auto& handlers = watches_[worker_name];
  for (auto& [k, _] : handlers)
    if (k == key) co_return;
  handlers.emplace_back(key, handler);
  if (auto existing = get(worker_name)) co_await handler(*existing);
}

Awaitable<bool> WorkerRegistry::register_worker(WorkerReadyData data) {
  bool is_local = data.runner == runner_name_;
  auto& target = is_local ? local_ : remote_[data.runner];
  if (target.contains(data.worker_name)) co_return false;
  if (auto existing = get(data.worker_name); existing && existing->runner != data.runner) {
    logger::warning("Worker '{}' registered on both '{}' and '{}'", data.worker_name, existing->runner, data.runner);
  }
  target[data.worker_name] = data;
  logger::debug("Worker '{}' ready ({})", data.worker_name, is_local ? "local" : data.runner);
  // Copy: a handler may add watches.
  auto handlers = watches_[data.worker_name];
  for (auto& [_, h] : handlers) co_await h(data);
  co_return true;
}

}  // namespace pipecat
