// logger::set_sink and the level filter.
#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pipecat/utils/logger.hpp"

using namespace pipecat;

namespace {

// Restores the global logger state after each test
struct LoggerState {
  logger::Level saved = logger::level();
  ~LoggerState() {
    logger::set_sink({});
    logger::set_level(saved);
  }
};

struct Recorder {
  std::mutex mutex;
  std::vector<std::pair<logger::Level, std::string>> messages;
  logger::Sink sink() {
    return [this](logger::Level level, std::string_view message) {
      std::lock_guard lock(mutex);
      messages.emplace_back(level, std::string(message));
    };
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(logger_sink)

BOOST_AUTO_TEST_CASE(sink_receives_messages_at_or_above_level) {
  LoggerState state;
  Recorder recorder;
  logger::set_level(logger::Level::Warning);
  logger::set_sink(recorder.sink());

  logger::info("dropped {}", 1);
  logger::warning("kept {}", 2);
  logger::error("kept {}", 3);

  BOOST_REQUIRE_EQUAL(recorder.messages.size(), 2u);
  BOOST_TEST((recorder.messages[0].first == logger::Level::Warning));
  BOOST_TEST(recorder.messages[0].second == "kept 2");  // no timestamp or level prefix
  BOOST_TEST((recorder.messages[1].first == logger::Level::Error));
  BOOST_TEST(recorder.messages[1].second == "kept 3");
}

BOOST_AUTO_TEST_CASE(empty_sink_restores_stderr) {
  LoggerState state;
  Recorder recorder;
  logger::set_level(logger::Level::Info);
  logger::set_sink(recorder.sink());
  logger::info("to the sink");
  logger::set_sink({});
  logger::info("to stderr (expected in the test output)");
  BOOST_TEST(recorder.messages.size() == 1u);
}

BOOST_AUTO_TEST_CASE(sink_that_logs_does_not_deadlock_or_recurse) {
  LoggerState state;
  logger::set_level(logger::Level::Info);
  std::atomic<int> calls{0};
  logger::set_sink([&calls](logger::Level, std::string_view) {
    ++calls;
    logger::error("logged from inside the sink (expected on stderr)");
  });
  logger::info("outer");
  BOOST_TEST(calls.load() == 1);
}

BOOST_AUTO_TEST_CASE(throwing_sink_does_not_propagate) {
  LoggerState state;
  logger::set_level(logger::Level::Info);
  logger::set_sink([](logger::Level, std::string_view) { throw std::runtime_error("sink failed"); });
  BOOST_CHECK_NO_THROW(logger::info("message"));
}

BOOST_AUTO_TEST_CASE(set_sink_waits_for_a_message_in_progress) {
  LoggerState state;
  logger::set_level(logger::Level::Info);
  std::atomic<bool> entered{false}, release{false}, replaced{false};
  logger::set_sink([&](logger::Level, std::string_view) {
    entered = true;
    while (!release) std::this_thread::yield();
  });

  std::thread logging([] { logger::info("slow"); });
  while (!entered) std::this_thread::yield();

  std::thread replacing([&] {
    logger::set_sink({});
    replaced = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  BOOST_TEST(!replaced.load());  // the old sink is still running

  release = true;
  logging.join();
  replacing.join();
  BOOST_TEST(replaced.load());
}

BOOST_AUTO_TEST_CASE(concurrent_messages_all_arrive) {
  LoggerState state;
  Recorder recorder;
  logger::set_level(logger::Level::Info);
  logger::set_sink(recorder.sink());
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([t] {
      for (int i = 0; i < 250; ++i) logger::info("thread {} message {}", t, i);
    });
  for (auto& th : threads) th.join();
  BOOST_TEST(recorder.messages.size() == 1000u);
}

BOOST_AUTO_TEST_SUITE_END()
