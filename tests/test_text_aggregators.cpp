// Text aggregators, and their use by a TTS service: tags, patterns, skipped types and text transforms.
#include <boost/test/unit_test.hpp>

#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/text/pattern_pair_aggregator.hpp"
#include "pipecat/utils/text/skip_tags_aggregator.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

std::vector<std::string> texts(const std::vector<Aggregation>& v) {
  std::vector<std::string> out;
  for (auto& a : v) out.push_back(a.text);
  return out;
}

/// Feeds `chunks` to `agg`, returning every aggregation, then the flush.
std::vector<Aggregation> feed(TextAggregator& agg, std::vector<std::string> chunks) {
  std::vector<Aggregation> out;
  for (auto& c : chunks)
    for (auto& a : run_sync(agg.aggregate(c))) out.push_back(std::move(a));
  if (auto rest = run_sync(agg.flush())) out.push_back(std::move(*rest));
  return out;
}

using Strings = std::vector<std::string>;

class RecordingTTS : public TTSService {
 public:
  explicit RecordingTTS(TTSServiceOptions options)
      : TTSService(json::object{}, [&] {
          options.stop_frame_timeout_s = 0.2;
          return std::move(options);
        }(), "RecordingTTS") {}
  Strings spoken;
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override {
    spoken.push_back(text);
    co_await append_audio(context_id, std::string(320, '\0'));
  }
};

RunTestResult speak(const std::shared_ptr<RecordingTTS>& tts, Strings chunks) {
  std::vector<FramePtr> frames{std::make_shared<LLMFullResponseStartFrame>()};
  for (auto& c : chunks) frames.push_back(std::make_shared<LLMTextFrame>(c));
  frames.push_back(std::make_shared<LLMFullResponseEndFrame>());
  frames.push_back(std::make_shared<SleepFrame>(0.5));
  return run_sync(run_test(tts, {.frames_to_send = std::move(frames)}));
}

Strings shown(const RunTestResult& r) {
  Strings out;
  for (auto& f : r.down)
    if (auto* t = frame_cast<TTSTextFrame>(f)) out.push_back(t->text);
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(text_aggregators)

BOOST_AUTO_TEST_CASE(a_sentence_is_released_when_the_next_word_starts) {
  SimpleTextAggregator agg;
  BOOST_TEST(texts(run_sync(agg.aggregate("Hello there. "))).empty());
  BOOST_TEST(texts(run_sync(agg.aggregate("How"))) == Strings{"Hello there."});
  BOOST_TEST(run_sync(agg.flush())->text == "How");
}

BOOST_AUTO_TEST_CASE(decimals_and_abbreviations_do_not_end_a_sentence) {
  SimpleTextAggregator agg;
  BOOST_TEST(texts(feed(agg, {"It costs 3.", "50 today. Dr. ", "Smith agrees."})) ==
             (Strings{"It costs 3.50 today.", "Dr. Smith agrees."}));
}

BOOST_AUTO_TEST_CASE(token_mode_passes_text_through) {
  SimpleTextAggregator agg(TextType::TOKEN);
  auto out = feed(agg, {"Hel", "lo."});
  BOOST_TEST(texts(out) == (Strings{"Hel", "lo."}));
  BOOST_TEST(out[0].type == TextType::TOKEN);
}

BOOST_AUTO_TEST_CASE(an_interruption_drops_the_pending_text) {
  SimpleTextAggregator agg;
  run_sync(agg.aggregate("Half a sen"));
  run_sync(agg.handle_interruption());
  BOOST_TEST(!run_sync(agg.flush()));
}

BOOST_AUTO_TEST_CASE(skip_tags_keep_tagged_text_in_one_sentence) {
  SkipTagsAggregator agg({{"<spell>", "</spell>"}});
  auto out = feed(agg, {"Say <spell>a. b. c.</spell> now. Then", " stop."});
  BOOST_TEST(texts(out) == (Strings{"Say <spell>a. b. c.</spell> now.", "Then stop."}));
}

BOOST_AUTO_TEST_CASE(skip_tags_hold_back_a_start_tag_split_across_tokens) {
  SkipTagsAggregator agg({{"<spell>", "</spell>"}}, TextType::TOKEN);
  BOOST_TEST(texts(run_sync(agg.aggregate("Say <sp"))) == Strings{"Say "});
  BOOST_TEST(texts(run_sync(agg.aggregate("ell>abc"))).empty());
  BOOST_TEST(texts(run_sync(agg.aggregate("</spell> ok"))) == Strings{"<spell>abc</spell> ok"});
}

BOOST_AUTO_TEST_CASE(a_removed_pattern_reaches_its_handler_and_leaves_the_text) {
  PatternPairAggregator agg;
  Strings seen;
  agg.add_pattern("voice", "<voice>", "</voice>", MatchAction::Remove)
      .on_pattern_match("voice", [&](const Aggregation& m) -> Awaitable<void> {
        seen.push_back(m.text);
        co_return;
      });
  auto out = feed(agg, {"Hi <voice>sarah</voice>there. Next", " one."});
  BOOST_TEST(seen == Strings{"sarah"});
  BOOST_TEST(texts(out) == (Strings{"Hi there.", "Next one."}));
}

BOOST_AUTO_TEST_CASE(an_aggregated_pattern_comes_out_on_its_own_with_its_delimiters) {
  PatternPairAggregator agg;
  agg.add_pattern("code", "<code>", "</code>", MatchAction::Aggregate);
  auto out = feed(agg, {"Look: <code>x = 1.</code> Done."});
  BOOST_REQUIRE_EQUAL(out.size(), 3u);
  BOOST_TEST(out[0].text == "Look:");
  BOOST_TEST(out[1].text == "x = 1.");
  BOOST_TEST(out[1].type == "code");
  BOOST_TEST(*out[1].full_match == "<code>x = 1.</code>");
  BOOST_TEST(out[2].text == "Done.");
}

BOOST_AUTO_TEST_CASE(a_kept_pattern_stays_with_its_sentence) {
  PatternPairAggregator agg;
  agg.add_pattern("em", "<em>", "</em>", MatchAction::Keep);
  BOOST_TEST(texts(feed(agg, {"A <em>big. deal</em> here. Then"})) == (Strings{"A <em>big. deal</em> here.", "Then"}));
}

BOOST_AUTO_TEST_CASE(an_unclosed_pattern_is_dropped_at_the_end) {
  PatternPairAggregator agg;
  agg.add_pattern("voice", "<voice>", "</voice>");
  BOOST_TEST(texts(feed(agg, {"Hello <voice>never closed"})) == Strings{"Hello"});
}

BOOST_AUTO_TEST_CASE(reserved_types_cannot_be_patterns) {
  PatternPairAggregator agg;
  BOOST_CHECK_THROW(agg.add_pattern(TextType::SENTENCE, "<a>", "</a>"), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(tts_transforms_change_what_is_synthesized_not_what_is_shown) {
  auto tts = std::make_shared<RecordingTTS>(TTSServiceOptions{});
  tts->add_text_transformer(
      [](std::string text, std::string) -> Awaitable<std::string> { co_return text + " ok"; }, TextType::SENTENCE);
  auto r = speak(tts, {"Hello. ", "Bye."});
  BOOST_TEST(tts->spoken == (Strings{"Hello. ok", "Bye. ok"}));
  BOOST_TEST(shown(r) == (Strings{"Hello.", "Bye."}));
}

BOOST_AUTO_TEST_CASE(a_removed_transform_no_longer_applies) {
  auto tts = std::make_shared<RecordingTTS>(TTSServiceOptions{});
  auto id = tts->add_text_transformer([](std::string t, std::string) -> Awaitable<std::string> { co_return t + "!"; });
  tts->remove_text_transformer(id);
  speak(tts, {"Hello."});
  BOOST_TEST(tts->spoken == Strings{"Hello."});
}

BOOST_AUTO_TEST_CASE(a_failing_transform_speaks_nothing_and_reports_the_error) {
  auto tts = std::make_shared<RecordingTTS>(TTSServiceOptions{});
  tts->add_text_transformer([](std::string, std::string) -> Awaitable<std::string> {
    throw std::runtime_error("boom");
    co_return "";
  });
  auto r = speak(tts, {"Hello."});
  BOOST_TEST(tts->spoken.empty());
  bool reported = false;
  for (auto& f : r.up) reported = reported || is<ErrorFrame>(f);
  BOOST_TEST(reported);
}

BOOST_AUTO_TEST_CASE(skipped_types_are_pushed_but_not_spoken) {
  auto aggregator = std::make_shared<PatternPairAggregator>();
  aggregator->add_pattern("code", "<code>", "</code>", MatchAction::Aggregate);
  TTSServiceOptions options;
  options.text_aggregator = aggregator;
  options.skip_text_types = {"code"};
  auto tts = std::make_shared<RecordingTTS>(options);
  auto r = speak(tts, {"Try this. <code>ls -a</code> Done."});
  BOOST_TEST(tts->spoken == (Strings{"Try this.", "Done."}));
  bool skipped = false;
  for (auto& f : r.down)
    if (auto* t = frame_cast<TTSTextFrame>(f); t && t->text_type == "code")
      skipped = t->skip_tts.value_or(false) && t->text == "ls -a" && t->raw_text == "<code>ls -a</code>";
  BOOST_TEST(skipped);
}

BOOST_AUTO_TEST_SUITE_END()
