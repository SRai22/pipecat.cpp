// Test helpers, the counterpart of pipecat.tests.utils.
#pragma once

#include <future>

#include "pipecat/utils/asyncio.hpp"

namespace pipecat {

/// Runs `coro` on a fresh io_context until it finishes, rethrowing its exception.
template <typename T>
T run_sync(Awaitable<T> coro) {
  asio::io_context ctx;
  auto fut = asio::co_spawn(ctx, std::move(coro), asio::use_future);
  ctx.run();
  return fut.get();
}

}  // namespace pipecat
