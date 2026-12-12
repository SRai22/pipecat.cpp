// The vision bot's spoken watch rules (examples/vision_voice_bot/rules.hpp), driven with scripted detections.
#include <boost/test/unit_test.hpp>

#include "../examples/vision_voice_bot/rules.hpp"

using namespace vision_rules;

namespace {

using std::chrono::milliseconds;

/// A fake clock and a detector that reports `counts`, one reading every 200 ms.
struct Scene {
  Engine engine;
  Clock::time_point now = Clock::now();
  std::vector<std::string> said;

  void show(const Counts& counts, double secs) {
    for (int i = 0; i < int(secs * 5); ++i) {
      engine.observe(counts, now);
      for (auto& a : engine.take_alerts(now)) said.push_back(a);
      now += milliseconds(200);
    }
  }
};

Rule rule(Rule::Kind kind, std::string label, int n = 1) {
  Rule r;
  r.kind = kind, r.label = std::move(label), r.n = n;
  return r;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(vision_rules_parse)

BOOST_AUTO_TEST_CASE(someone_walks_in_is_a_person_appearing) {
  for (const char* text : {"Tell me when someone walks in.", "let me know when a person appears", "Warn me if anybody shows up!"}) {
    auto p = parse(text);
    BOOST_CHECK_MESSAGE(p.type == Parsed::Type::Add, text);
    BOOST_CHECK(p.rule.kind == Rule::Kind::Appears);
    BOOST_CHECK_EQUAL(p.rule.label, "person");
  }
}

BOOST_AUTO_TEST_CASE(leaving_and_gone_are_disappearing) {
  for (const char* text : {"Tell me when the person leaves", "let me know if the laptop is gone", "tell me when my cell phone disappears"}) {
    auto p = parse(text);
    BOOST_CHECK_MESSAGE(p.type == Parsed::Type::Add && p.rule.kind == Rule::Kind::Disappears, text);
  }
  BOOST_CHECK_EQUAL(parse("tell me when my phone disappears").rule.label, "cell phone");
}

BOOST_AUTO_TEST_CASE(counts_say_how_many_it_takes) {
  auto more = parse("Warn me if there are more than 3 chairs");
  BOOST_CHECK(more.rule.kind == Rule::Kind::AtLeast);
  BOOST_CHECK_EQUAL(more.rule.n, 4);
  BOOST_CHECK_EQUAL(more.rule.label, "chair");
  BOOST_CHECK_EQUAL(parse("tell me if there are at least two cups").rule.n, 2);
  BOOST_CHECK_EQUAL(parse("tell me when there are 5 or more people").rule.n, 5);
  BOOST_CHECK_EQUAL(parse("tell me when there are 5 or more people").rule.label, "person");
}

BOOST_AUTO_TEST_CASE(longer_labels_and_plurals_win) {
  BOOST_CHECK_EQUAL(parse("tell me when the dining table appears").rule.label, "dining table");
  BOOST_CHECK_EQUAL(parse("tell me when a teddy bear appears").rule.label, "teddy bear");
  BOOST_CHECK_EQUAL(parse("tell me when buses show up").rule.label, "bus");
}

BOOST_AUTO_TEST_CASE(clearing_and_ordinary_questions) {
  BOOST_CHECK(parse("Stop watching.").type == Parsed::Type::Clear);
  BOOST_CHECK(parse("please cancel all alerts").type == Parsed::Type::Clear);
  for (const char* text : {"What do you see?", "How many people are there?", "Is anyone in the room?", "what colour is the chair"})
    BOOST_CHECK_MESSAGE(parse(text).type == Parsed::Type::None, text);
}

BOOST_AUTO_TEST_CASE(an_unknown_object_asks_which_one) {
  auto p = parse("tell me when the flux capacitor appears");
  BOOST_CHECK(p.type == Parsed::Type::Unclear);
  BOOST_CHECK(!reply_for(p, 0).empty());
}

BOOST_AUTO_TEST_CASE(replies_describe_the_rule) {
  BOOST_CHECK_EQUAL(reply_for(parse("tell me when someone walks in"), 0), "OK, I'll tell you when a person appears.");
  BOOST_CHECK_EQUAL(reply_for(parse("tell me when an umbrella appears"), 0), "OK, I'll tell you when an umbrella appears.");
  BOOST_CHECK_EQUAL(reply_for(parse("warn me if there are more than 3 chairs"), 0), "OK, I'll tell you when there are 4 or more chairs.");
  BOOST_CHECK_EQUAL(reply_for(parse("stop watching"), 2), "OK, I stopped watching.");
  BOOST_CHECK_EQUAL(reply_for(parse("stop watching"), 0), "I wasn't watching for anything.");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(vision_rules_engine)

BOOST_AUTO_TEST_CASE(a_person_appearing_is_announced_once) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "person"));
  s.show({}, 2);
  BOOST_CHECK(s.said.empty());
  s.show({{"person", 1}}, 3);
  BOOST_REQUIRE_EQUAL(s.said.size(), 1u);
  BOOST_CHECK_EQUAL(s.said[0], "A person just appeared.");
}

BOOST_AUTO_TEST_CASE(with_people_always_in_view_a_new_arrival_is_announced) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "person"));
  s.show({{"person", 2}}, 4);
  BOOST_CHECK(s.said.empty());
  s.show({{"person", 3}}, 2);
  BOOST_REQUIRE_EQUAL(s.said.size(), 1u);
  BOOST_CHECK_EQUAL(s.said[0], "A person just appeared.");
}

BOOST_AUTO_TEST_CASE(a_third_person_flickering_in_and_out_is_not_an_arrival) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "person"));
  s.show({{"person", 2}}, 3);
  for (int i = 0; i < 8; ++i) {
    s.show({{"person", 3}}, 0.4);
    s.show({{"person", 2}}, 0.8);
  }
  BOOST_CHECK(s.said.empty());
}

BOOST_AUTO_TEST_CASE(one_of_two_leaving_is_announced_as_left_not_gone) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Disappears, "person"));
  s.show({{"person", 2}}, 3);
  s.show({{"person", 1}}, 3);
  BOOST_REQUIRE_EQUAL(s.said.size(), 1u);
  BOOST_CHECK_EQUAL(s.said[0], "A person left.");
  s.show({{"person", 1}}, 10);
  s.show({}, 4);  // the last one goes, after the cooldown
  BOOST_REQUIRE_EQUAL(s.said.size(), 2u);
  BOOST_CHECK_EQUAL(s.said[1], "The person is gone.");
}

BOOST_AUTO_TEST_CASE(someone_leaving_and_coming_back_is_announced_on_return) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "person"));
  s.show({{"person", 2}}, 3);
  s.show({{"person", 1}}, 4);  // one steps out: the level drops silently
  BOOST_CHECK(s.said.empty());
  s.show({{"person", 2}}, 3);
  BOOST_CHECK_EQUAL(s.said.size(), 1u);
}

BOOST_AUTO_TEST_CASE(someone_already_there_is_not_announced) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "person"));
  s.show({{"person", 1}}, 5);
  BOOST_CHECK(s.said.empty());
}

BOOST_AUTO_TEST_CASE(a_flicker_does_not_trigger) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "person"));
  s.show({}, 2);
  for (int i = 0; i < 5; ++i) {  // in view for 0.6 s, then gone, again and again
    s.show({{"person", 1}}, 0.6);
    s.show({}, 0.6);
  }
  BOOST_CHECK(s.said.empty());
}

BOOST_AUTO_TEST_CASE(a_brief_dropout_does_not_end_a_stay) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Disappears, "person"));
  s.show({{"person", 1}}, 3);
  s.show({}, 1.2);  // below the 2 s hold
  s.show({{"person", 1}}, 3);
  BOOST_CHECK(s.said.empty());
}

BOOST_AUTO_TEST_CASE(leaving_is_announced_after_the_hold) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Disappears, "person"));
  s.show({{"person", 1}}, 3);
  s.show({}, 4);
  BOOST_REQUIRE_EQUAL(s.said.size(), 1u);
  BOOST_CHECK_EQUAL(s.said[0], "The person is gone.");
}

BOOST_AUTO_TEST_CASE(counts_are_announced_with_the_number_seen) {
  Scene s;
  s.engine.add(rule(Rule::Kind::AtLeast, "chair", 4));
  s.show({{"chair", 2}}, 2);
  s.show({{"chair", 3}}, 2);
  BOOST_CHECK(s.said.empty());
  s.show({{"chair", 5}}, 2);
  BOOST_REQUIRE_EQUAL(s.said.size(), 1u);
  BOOST_CHECK_EQUAL(s.said[0], "I can see 5 chairs now.");
}

BOOST_AUTO_TEST_CASE(a_rule_waits_out_its_cooldown) {
  Scene s;
  s.engine.add(rule(Rule::Kind::Appears, "dog"));
  s.show({}, 1);
  s.show({{"dog", 1}}, 2);   // fires
  s.show({}, 3);             // gone
  s.show({{"dog", 1}}, 2);   // back within the 10 s cooldown: silent
  BOOST_CHECK_EQUAL(s.said.size(), 1u);
  s.show({}, 3);
  s.show({{"dog", 1}}, 2);   // well after the cooldown
  BOOST_CHECK_EQUAL(s.said.size(), 2u);
}

BOOST_AUTO_TEST_CASE(stale_announcements_are_dropped_not_spoken_late) {
  Engine engine;
  auto t = Clock::now();
  engine.add(rule(Rule::Kind::Appears, "cat"));
  engine.observe({}, t);
  for (int i = 0; i <= 10; ++i) engine.observe({{"cat", 1}}, t + milliseconds(200 * i));  // fires after 1 s
  BOOST_CHECK(engine.take_alerts(t + std::chrono::seconds(30)).empty());
}

BOOST_AUTO_TEST_CASE(add_dedupes_and_clear_forgets) {
  Engine engine;
  BOOST_CHECK(engine.add(rule(Rule::Kind::Appears, "person")));
  BOOST_CHECK(engine.add(rule(Rule::Kind::Appears, "person")));
  BOOST_CHECK(engine.add(rule(Rule::Kind::Disappears, "person")));
  BOOST_CHECK_EQUAL(engine.size(), 2u);
  BOOST_CHECK_EQUAL(engine.clear(), 2u);
  BOOST_CHECK_EQUAL(engine.size(), 0u);
}

BOOST_AUTO_TEST_CASE(there_is_a_limit_on_rules) {
  Engine engine;
  size_t added = 0;
  for (const auto& label : known_labels()) added += engine.add(rule(Rule::Kind::Appears, label));
  BOOST_CHECK_EQUAL(added, Settings{}.max_rules);
}

BOOST_AUTO_TEST_SUITE_END()
