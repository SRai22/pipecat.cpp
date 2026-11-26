#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "pipecat/pipeline/service_switcher.hpp"
#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/services/ai_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

/// Records every frame it receives and passes it on, except settings updates addressed to itself,
/// which it consumes the way a real service does.
class RecordingLane : public FrameProcessor {
 public:
  explicit RecordingLane(std::string lane_name) : FrameProcessor({.name = std::move(lane_name)}, "RecordingLane") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    seen.push_back(frame);
    auto* update = frame_cast<ServiceUpdateSettingsFrame>(frame);
    if (update && update->service == this) co_return;
    co_await push_frame(frame, direction);
  }

  Awaitable<void> cleanup() override {
    cleaned = true;
    co_await FrameProcessor::cleanup();
  }

  template <typename T>
  size_t count() const {
    return static_cast<size_t>(std::ranges::count_if(seen, [](const FramePtr& f) { return is<T>(f); }));
  }

  /// The type names of what it received after the StartFrame, in order.
  std::vector<std::string> received_types() const {
    std::vector<std::string> out;
    for (auto& f : seen)
      if (!is<StartFrame>(f) && !is<EndFrame>(f)) out.push_back(f->type_name());
    return out;
  }

  std::vector<FramePtr> seen;
  bool cleaned = false;
};

/// A service that publishes metadata under its own name, as every STT/TTS/LLM service does.
class MetadataLane : public AIService {
 public:
  explicit MetadataLane(std::string lane_name)
      : AIService(json::object{}, FrameProcessorOptions{.name = std::move(lane_name)}, "MetadataLane") {}

  std::shared_ptr<ServiceMetadataFrame> service_metadata_frame() override {
    auto f = std::make_shared<STTMetadataFrame>();
    f->service_name = name();
    return f;
  }

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await AIService::process_frame(frame, direction);
    co_await push_frame(frame, direction);
  }
};

struct Setup {
  std::vector<std::shared_ptr<RecordingLane>> lanes;
  std::shared_ptr<ServiceSwitcher> switcher;
};

Setup make_setup(size_t n = 3) {
  Setup s;
  std::vector<FrameProcessorPtr> services;
  for (size_t i = 0; i < n; ++i) {
    auto lane = std::make_shared<RecordingLane>("lane" + std::to_string(i));
    s.lanes.push_back(lane);
    services.push_back(lane);
  }
  s.switcher = std::make_shared<ServiceSwitcher>(services);
  return s;
}

RunTestResult run(const Setup& s, std::vector<FramePtr> frames) {
  return run_sync(run_test(s.switcher, {.frames_to_send = std::move(frames)}));
}

FramePtr speak(const std::string& text = "hi") { return std::make_shared<TTSSpeakFrame>(text); }
FramePtr switch_to(FrameProcessor* service) { return std::make_shared<ManuallySwitchServiceFrame>(service); }
/// For frames that no service records, so there is nothing to wait on.
FramePtr settle() { return std::make_shared<SleepFrame>(0.2); }
FramePtr until(std::function<bool()> done) { return wait_until_frame(std::move(done)); }

std::shared_ptr<TTSUpdateSettingsFrame> update_for(FrameProcessor* service) {
  auto f = std::make_shared<TTSUpdateSettingsFrame>(json::object{{"voice", "v"}});
  f->service = service;
  return f;
}

template <typename T>
size_t count_in(const std::vector<FramePtr>& frames) {
  return static_cast<size_t>(std::ranges::count_if(frames, [](const FramePtr& f) { return is<T>(f); }));
}

/// A service that fails every TTSSpeakFrame it gets with `category`, or records it when `category` is unset.
class FailingLane : public FrameProcessor {
 public:
  explicit FailingLane(std::string lane_name) : FrameProcessor({.name = std::move(lane_name)}, "FailingLane") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (is<TTSSpeakFrame>(frame)) {
      if (fail_with) {
        co_await push_error("lane failed", nullptr, false, fail_with);
      } else {
        ++spoken;
      }
      co_return;
    }
    co_await push_frame(frame, direction);
  }

  std::optional<ErrorCategory> fail_with;
  int spoken = 0;
};

struct FailoverSetup {
  std::vector<std::shared_ptr<FailingLane>> lanes;
  std::shared_ptr<ServiceSwitcher> switcher;
  std::vector<bool> usable_changes;  ///< the switcher's on_usable_changed values
};

FailoverSetup make_failover(size_t n = 2) {
  FailoverSetup s;
  std::vector<FrameProcessorPtr> services;
  for (size_t i = 0; i < n; ++i) {
    auto lane = std::make_shared<FailingLane>("fail" + std::to_string(i));
    s.lanes.push_back(lane);
    services.push_back(lane);
  }
  s.switcher = std::make_shared<ServiceSwitcher>(services, [](std::vector<FrameProcessorPtr> members) {
    return std::make_shared<ServiceSwitcherStrategyFailover>(std::move(members));
  });
  s.switcher->add_event_handler("on_usable_changed", [&s](bool usable) { s.usable_changes.push_back(usable); });
  return s;
}

std::vector<const ErrorFrame*> errors_in(const RunTestResult& r) {
  std::vector<const ErrorFrame*> out;
  for (auto& f : r.up)
    if (auto* e = frame_cast<ErrorFrame>(f)) out.push_back(e);
  return out;
}
}  // namespace

BOOST_AUTO_TEST_SUITE(service_switcher)

BOOST_AUTO_TEST_CASE(outside_metadata_reaches_every_service_and_leaves_once) {
  auto s = make_setup();
  auto metadata = std::make_shared<STTMetadataFrame>();
  metadata->service_name = "upstream_stt";
  auto result = run(s, {metadata, std::make_shared<SleepFrame>(0.1)});
  for (auto& lane : s.lanes) BOOST_TEST(lane->count<STTMetadataFrame>() == 1u);
  auto out = std::ranges::count_if(result.down, [](const FramePtr& f) { return is<STTMetadataFrame>(f); });
  BOOST_TEST(out == 1);
}

BOOST_AUTO_TEST_CASE(a_data_frame_reaches_only_the_active_service_and_start_reaches_all) {
  auto s = make_setup();
  auto r = run(s, {speak()});
  BOOST_TEST(s.lanes[0]->count<TTSSpeakFrame>() == 1u);
  BOOST_TEST(s.lanes[1]->count<TTSSpeakFrame>() == 0u);
  BOOST_TEST(s.lanes[2]->count<TTSSpeakFrame>() == 0u);
  for (auto& lane : s.lanes) BOOST_TEST(lane->count<StartFrame>() == 1u);
  BOOST_TEST(count_in<TTSSpeakFrame>(r.down) == 1u);
}

BOOST_AUTO_TEST_CASE(switching_moves_the_traffic_and_swallows_the_switch_frame) {
  auto s = make_setup();
  std::vector<FrameProcessor*> switched;
  s.switcher->strategy().add_event_handler("on_service_switched", [&](FrameProcessor* service) { switched.push_back(service); });
  auto r = run(s, {speak("a"), switch_to(s.lanes[1].get()), speak("b"),
                   until([&] { return s.lanes[1]->count<TTSSpeakFrame>() == 1u; })});
  BOOST_TEST(s.lanes[0]->count<TTSSpeakFrame>() == 1u);
  BOOST_TEST(s.lanes[1]->count<TTSSpeakFrame>() == 1u);
  BOOST_TEST(s.lanes[2]->count<TTSSpeakFrame>() == 0u);
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[1].get());
  for (auto& lane : s.lanes) BOOST_TEST(lane->count<ManuallySwitchServiceFrame>() == 0u);
  BOOST_TEST(count_in<ManuallySwitchServiceFrame>(r.down) == 0u);
  BOOST_REQUIRE_EQUAL(switched.size(), 1u);
  BOOST_TEST(switched[0] == s.lanes[1].get());
}

BOOST_AUTO_TEST_CASE(a_switch_to_a_service_that_is_not_ours_changes_nothing_and_keeps_going) {
  auto s = make_setup();
  auto outsider = std::make_shared<RecordingLane>("outsider");
  auto r = run(s, {switch_to(outsider.get()), speak()});
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[0].get());
  BOOST_TEST(s.lanes[0]->count<TTSSpeakFrame>() == 1u);
  // The frame was not for us, so it continued through the active branch (it may be meant for another switcher).
  BOOST_TEST(s.lanes[0]->count<ManuallySwitchServiceFrame>() == 1u);
  BOOST_TEST(count_in<ManuallySwitchServiceFrame>(r.down) == 1u);
}

BOOST_AUTO_TEST_CASE(system_frames_reach_only_the_active_service) {
  auto s = make_setup();
  run(s, {std::make_shared<InterruptionFrame>(), until([&] { return s.lanes[0]->count<InterruptionFrame>() == 1u; })});
  BOOST_TEST(s.lanes[0]->count<InterruptionFrame>() == 1u);
  BOOST_TEST(s.lanes[1]->count<InterruptionFrame>() == 0u);
  BOOST_TEST(s.lanes[2]->count<InterruptionFrame>() == 0u);
}

BOOST_AUTO_TEST_CASE(a_settings_update_for_an_inactive_service_reaches_it_and_the_rest_see_it_once) {
  auto s = make_setup();
  auto r = run(s, {update_for(s.lanes[2].get()), until([&] {
                     return s.lanes[2]->count<TTSUpdateSettingsFrame>() == 1u && s.lanes[0]->count<TTSUpdateSettingsFrame>() == 1u;
                   })});
  BOOST_TEST(s.lanes[2]->count<TTSUpdateSettingsFrame>() == 1u);
  BOOST_TEST(s.lanes[1]->count<TTSUpdateSettingsFrame>() == 0u);
  // The active branch carries the original on; the target consumed its copy.
  BOOST_TEST(s.lanes[0]->count<TTSUpdateSettingsFrame>() == 1u);
  BOOST_TEST(count_in<TTSUpdateSettingsFrame>(r.down) == 1u);
}

BOOST_AUTO_TEST_CASE(an_unaddressed_settings_update_reaches_the_active_service_only) {
  auto s = make_setup();
  auto r = run(s, {std::make_shared<TTSUpdateSettingsFrame>(json::object{{"voice", "v"}}),
                   until([&] { return s.lanes[0]->count<TTSUpdateSettingsFrame>() == 1u; })});
  BOOST_TEST(s.lanes[0]->count<TTSUpdateSettingsFrame>() == 1u);
  BOOST_TEST(s.lanes[1]->count<TTSUpdateSettingsFrame>() == 0u);
  BOOST_TEST(s.lanes[2]->count<TTSUpdateSettingsFrame>() == 0u);
  BOOST_TEST(count_in<TTSUpdateSettingsFrame>(r.down) == 1u);
}

BOOST_AUTO_TEST_CASE(a_settings_update_that_opts_in_reaches_every_service_and_leaves_once) {
  auto s = make_setup();
  auto update = std::make_shared<TTSUpdateSettingsFrame>(json::object{{"voice", "v"}});
  update->reach_inactive_services = true;
  auto r = run(s, {update, until([&] {
                     return std::ranges::all_of(s.lanes, [](auto& lane) { return lane->template count<TTSUpdateSettingsFrame>() == 1u; });
                   })});
  for (auto& lane : s.lanes) BOOST_TEST(lane->count<TTSUpdateSettingsFrame>() == 1u);
  BOOST_TEST(count_in<TTSUpdateSettingsFrame>(r.down) == 1u);
}

BOOST_AUTO_TEST_CASE(frames_arrive_in_the_order_they_were_sent_across_a_switch) {
  auto s = make_setup();
  run(s, {switch_to(s.lanes[1].get()), update_for(s.lanes[1].get()), speak("a"),
          until([&] { return s.lanes[1]->count<TTSSpeakFrame>() == 1u; })});
  auto types = s.lanes[1]->received_types();
  // The switch asks the newly active service for its metadata first; then the traffic in sending order.
  std::vector<std::string> expected{"ServiceSwitcherRequestMetadataFrame", "TTSUpdateSettingsFrame", "TTSSpeakFrame"};
  BOOST_TEST(types == expected, boost::test_tools::per_element());
  BOOST_TEST(s.lanes[0]->count<TTSSpeakFrame>() == 0u);
}

BOOST_AUTO_TEST_CASE(a_server_message_between_queued_frames_jumps_the_queue_and_reaches_one_service_once) {
  // RTVIServerMessageFrame is a system frame: it is handled ahead of the switch, settings update and
  // speech queued before it, so it goes to the service active when it arrives (lane0), not the new one.
  auto s = make_setup();
  run(s, {switch_to(s.lanes[1].get()), update_for(s.lanes[1].get()), std::make_shared<RTVIServerMessageFrame>(), speak("a"),
          until([&] { return s.lanes[1]->count<TTSSpeakFrame>() == 1u && s.lanes[0]->count<RTVIServerMessageFrame>() == 1u; })});
  std::vector<std::string> expected{"ServiceSwitcherRequestMetadataFrame", "TTSUpdateSettingsFrame", "TTSSpeakFrame"};
  BOOST_TEST(s.lanes[1]->received_types() == expected, boost::test_tools::per_element());
  BOOST_TEST(s.lanes[0]->count<RTVIServerMessageFrame>() == 1u);
  BOOST_TEST(s.lanes[2]->count<RTVIServerMessageFrame>() == 0u);
}

BOOST_AUTO_TEST_CASE(only_the_active_services_metadata_gets_out_and_a_switch_republishes_it) {
  std::vector<FrameProcessorPtr> services;
  auto a = std::make_shared<MetadataLane>("meta-a");
  auto b = std::make_shared<MetadataLane>("meta-b");
  services.push_back(a);
  services.push_back(b);
  auto switcher = std::make_shared<ServiceSwitcher>(services);

  auto r = run_sync(run_test(switcher, {.frames_to_send = {switch_to(b.get()), settle()}}));
  std::vector<std::string> names;
  for (auto& f : r.down)
    if (auto* m = frame_cast<ServiceMetadataFrame>(f)) names.push_back(m->service_name);
  std::vector<std::string> expected{"meta-a", "meta-b"};  // a at start, b after the switch
  BOOST_TEST(names == expected, boost::test_tools::per_element());
  BOOST_TEST(count_in<ServiceSwitcherRequestMetadataFrame>(r.down) == 0u);
}

BOOST_AUTO_TEST_CASE(switching_back_and_reselecting_work_and_end_reaches_every_service) {
  auto s = make_setup();
  int switches = 0;
  s.switcher->strategy().add_event_handler("on_service_switched", [&](FrameProcessor*) { ++switches; });
  run(s, {speak("a"), switch_to(s.lanes[1].get()), speak("b"), switch_to(s.lanes[0].get()), speak("c"),
          switch_to(s.lanes[0].get()), until([&] { return switches == 3; })});
  BOOST_TEST(s.lanes[0]->count<TTSSpeakFrame>() == 2u);
  BOOST_TEST(s.lanes[1]->count<TTSSpeakFrame>() == 1u);
  BOOST_TEST(s.lanes[2]->count<TTSSpeakFrame>() == 0u);
  BOOST_TEST(switches == 3);  // selecting the active service again still counts
  for (auto& lane : s.lanes) BOOST_TEST(lane->count<EndFrame>() == 1u);
}

BOOST_AUTO_TEST_CASE(cleanup_reaches_every_service) {
  auto s = make_setup();
  run(s, {speak()});
  for (auto& lane : s.lanes) BOOST_TEST(lane->cleaned);
}

BOOST_AUTO_TEST_CASE(a_permanent_failure_of_the_active_service_switches_to_the_next_without_an_error_getting_out) {
  auto s = make_failover(3);
  s.lanes[0]->fail_with = ErrorCategory::Authentication;
  std::vector<FrameProcessor*> switched;
  s.switcher->strategy().add_event_handler("on_service_switched", [&](FrameProcessor* f) { switched.push_back(f); });
  auto r = run_sync(run_test(s.switcher, {.frames_to_send = {speak("a"), until([&] { return !switched.empty(); }), speak("b"),
                                                            until([&] { return s.lanes[1]->spoken == 1; })}}));
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[1].get());
  BOOST_TEST(errors_in(r).empty());
  BOOST_TEST(s.switcher->is_usable());
  BOOST_TEST(s.lanes[2]->spoken == 0);
}

BOOST_AUTO_TEST_CASE(failover_wraps_around_and_skips_unusable_services) {
  auto s = make_failover(3);
  s.lanes[2]->fail_with = ErrorCategory::Authentication;
  run_sync([&]() -> Awaitable<void> {
    co_await s.lanes[0]->set_usable(false);
    co_await s.switcher->strategy().handle_frame(switch_to(s.lanes[2].get()), FrameDirection::Downstream);
    BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[2].get());
  }());
  s.lanes[1]->fail_with = std::nullopt;
  auto r = run_sync(run_test(s.switcher, {.frames_to_send = {speak("a"), until([&] { return s.lanes[1]->spoken == 0 && !s.lanes[2]->is_usable(); }),
                                                            settle(), speak("b"), until([&] { return s.lanes[1]->spoken == 1; })}}));
  // lane2 failed; lane0 (next, wrapping) is unusable, so lane1 is chosen.
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[1].get());
  BOOST_TEST(errors_in(r).empty());
}

BOOST_AUTO_TEST_CASE(when_no_service_is_usable_the_switcher_reports_the_failure_and_becomes_unusable) {
  auto s = make_failover(2);
  s.lanes[0]->fail_with = ErrorCategory::Authentication;
  s.lanes[1]->fail_with = ErrorCategory::Authentication;
  auto r = run_sync(run_test(s.switcher, {.frames_to_send = {speak("a"), until([&] { return s.switcher->strategy().active_service() == s.lanes[1].get(); }),
                                                            speak("b"), until([&] { return !s.switcher->is_usable(); }), settle()}}));
  BOOST_TEST(!s.switcher->is_usable());
  auto errors = errors_in(r);
  BOOST_REQUIRE_EQUAL(errors.size(), 1u);
  BOOST_TEST((errors[0]->processor == s.switcher.get()));  // the switcher's, not the member's
  BOOST_REQUIRE_EQUAL(s.usable_changes.size(), 1u);
  BOOST_TEST(!s.usable_changes[0]);
}

BOOST_AUTO_TEST_CASE(a_transient_error_does_not_switch_and_travels_on) {
  auto s = make_failover(2);
  s.lanes[0]->fail_with = ErrorCategory::Server;
  auto r = run_sync(run_test(s.switcher, {.frames_to_send = {speak("a"), wait_until_frame([](const RunTestResult& r) { return !errors_in(r).empty(); })}}));
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[0].get());
  BOOST_TEST(s.lanes[0]->is_usable());
  auto errors = errors_in(r);
  BOOST_REQUIRE_EQUAL(errors.size(), 1u);
  BOOST_TEST((errors[0]->processor == s.lanes[0].get()));
}

BOOST_AUTO_TEST_CASE(a_manual_switch_to_an_unusable_service_is_refused) {
  auto s = make_failover(2);
  run_sync([&]() -> Awaitable<void> { co_await s.lanes[1]->set_usable(false); }());
  run_sync(run_test(s.switcher, {.frames_to_send = {switch_to(s.lanes[1].get()), settle(), speak("a"),
                                                   until([&] { return s.lanes[0]->spoken == 1; })}}));
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[0].get());
}

BOOST_AUTO_TEST_CASE(a_service_that_recovers_can_be_switched_back_to) {
  auto s = make_failover(2);
  s.lanes[0]->fail_with = ErrorCategory::Authentication;
  RunTestResult r;
  run_sync([&]() -> Awaitable<void> {
    auto ex = co_await asio::this_coro::executor;
    asio::co_spawn(
        ex,
        [&]() -> Awaitable<void> {
          co_await wait_until([&] { return s.switcher->strategy().active_service() == s.lanes[1].get(); });
          s.lanes[0]->fail_with = std::nullopt;
          co_await s.lanes[0]->set_usable(true);
        },
        asio::detached);
    // Built first: GCC 13 crashes on a braced list passed to a coroutine.
    std::vector<FramePtr> frames{
        speak("a"),
        until([&] { return s.switcher->strategy().active_service() == s.lanes[1].get() && s.lanes[0]->is_usable(); }),
        switch_to(s.lanes[0].get()), speak("b"), until([&] { return s.lanes[0]->spoken == 1; })};
    r = co_await run_test(s.switcher, {.frames_to_send = std::move(frames)});
  }());
  BOOST_TEST(s.switcher->strategy().active_service() == s.lanes[0].get());
  BOOST_TEST(s.lanes[0]->spoken == 1);
}

BOOST_AUTO_TEST_CASE(a_switcher_built_over_unusable_members_reports_when_one_recovers) {
  std::vector<std::shared_ptr<FailingLane>> lanes{std::make_shared<FailingLane>("a"), std::make_shared<FailingLane>("b")};
  run_sync([&]() -> Awaitable<void> {
    for (auto& l : lanes) co_await l->set_usable(false);
  }());
  ServiceSwitcher switcher(std::vector<FrameProcessorPtr>(lanes.begin(), lanes.end()));
  BOOST_TEST(!switcher.is_usable());
  std::vector<bool> changes;
  switcher.add_event_handler("on_usable_changed", [&](bool usable) { changes.push_back(usable); });
  run_sync([&]() -> Awaitable<void> { co_await lanes[1]->set_usable(true); }());
  BOOST_TEST(switcher.is_usable());
  BOOST_REQUIRE_EQUAL(changes.size(), 1u);
  BOOST_TEST(changes[0]);
}

BOOST_AUTO_TEST_CASE(a_member_event_after_the_switcher_is_gone_is_harmless) {
  auto lane = std::make_shared<FailingLane>("a");
  {
    ServiceSwitcher switcher(std::vector<FrameProcessorPtr>{lane});
  }
  run_sync([&]() -> Awaitable<void> { co_await lane->set_usable(false); }());
  BOOST_TEST(!lane->is_usable());
}

BOOST_AUTO_TEST_CASE(a_switcher_needs_at_least_one_service) {
  BOOST_CHECK_THROW(ServiceSwitcher(std::vector<FrameProcessorPtr>{}), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(a_strategy_factory_that_returns_nothing_is_rejected) {
  std::vector<FrameProcessorPtr> services{std::make_shared<RecordingLane>("only")};
  auto none = [](std::vector<FrameProcessorPtr>) { return std::shared_ptr<ServiceSwitcherStrategy>(); };
  BOOST_CHECK_THROW(ServiceSwitcher(services, none), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
