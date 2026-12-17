#include <boost/test/unit_test.hpp>

#include "pipecat/adapters/tts/services/elevenlabs_adapter.hpp"
#include "pipecat/expressive/formatter.hpp"
#include "pipecat/expressive/instructions.hpp"
#include "pipecat/services/openai/llm.hpp"
#include "pipecat/services/tts_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

ExpressionFormatter elevenlabs_formatter() {
  static const auto adapter = std::make_shared<ElevenLabsAudioTagExpressionAdapter>();
  return ExpressionFormatter([] { return adapter; }, "test");
}

std::string for_elevenlabs(const std::string& unit) {
  auto formatter = elevenlabs_formatter();
  return formatter.format(formatter.parse(unit));
}

/// Performs ElevenLabs' audio tags and records what it is asked to speak.
class ExpressiveTTS : public TTSService {
 public:
  explicit ExpressiveTTS(bool expressive)
      : TTSService(json::object{{"voice", "mock"}}, {.expressive = expressive}, "ExpressiveTTS") {}
  std::vector<std::string> spoken;

  std::shared_ptr<BaseExpressionAdapter> get_expression_adapter() override {
    static const auto adapter = std::make_shared<ElevenLabsAudioTagExpressionAdapter>();
    return adapter;
  }
  Awaitable<void> run_tts(const std::string& text, const std::string& context_id) override {
    spoken.push_back(text);
    co_await append_audio(context_id, std::string(sample_rate() / 100 * 2, '\0'));
  }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(expression_tags)

BOOST_AUTO_TEST_CASE(strip_leaves_the_words_alone) {
  BOOST_TEST(strip_expression_tags("<<warm>> It's [[laugh]] ^^back^^ up.") == "It's back up.");
  BOOST_TEST(strip_expression_tags("Your code is <<slow: A B 7>>.") == "Your code is A B 7.");
  BOOST_TEST(strip_expression_tags("Hi [[laugh]], there.") == "Hi, there.");
  BOOST_TEST(strip_expression_tags("<<calm>>Okay. [[pause 300]] Next.") == "Okay. Next.");
  BOOST_TEST(strip_expression_tags("No tags here.") == "No tags here.");
}

BOOST_AUTO_TEST_CASE(unfinished_tags_and_emphasis_are_never_spoken) {
  BOOST_TEST(strip_expression_tags("Hello <<wa") == "Hello");
  BOOST_TEST(strip_expression_tags("Hello [[lau") == "Hello");
  BOOST_TEST(strip_expression_tags("Hello ^^there") == "Hello there");
}

BOOST_AUTO_TEST_CASE(a_delivery_lasts_until_the_next_one_across_units) {
  auto formatter = elevenlabs_formatter();
  auto first = formatter.parse("<<calm>> All set.");
  auto second = formatter.parse(" Bye.");
  BOOST_TEST(std::get<ExpressionText>(first[0]).delivery == std::vector<std::string>{"calm"});
  BOOST_TEST(std::get<ExpressionText>(second[0]).delivery == std::vector<std::string>{"calm"});
  formatter.reset();
  BOOST_TEST(std::get<ExpressionText>(formatter.parse(" Hi.")[0]).delivery.empty());
}

BOOST_AUTO_TEST_CASE(whole_text_starts_in_the_baseline_and_the_response_carries_on) {
  auto formatter = elevenlabs_formatter();
  formatter.parse("<<calm>> Starting.");
  auto announcement = formatter.parse("One moment.", true);
  BOOST_TEST(std::get<ExpressionText>(announcement[0]).delivery.empty());
  BOOST_TEST(std::get<ExpressionText>(formatter.parse(" Back.")[0]).delivery == std::vector<std::string>{"calm"});
}

BOOST_AUTO_TEST_CASE(elevenlabs_gets_audio_tags_and_capital_emphasis) {
  BOOST_TEST(for_elevenlabs("<<warm>> It's [[laugh]] ^^back^^ up.") == "[warmly] It's [laughs] BACK up.");
}

BOOST_AUTO_TEST_CASE(elevenlabs_slow_span_and_pause) {
  BOOST_TEST(for_elevenlabs("Your code is <<slow: A B 7>>. [[pause 300]] Anything else?") ==
             "Your code is [slowly] A B 7. [short pause] Anything else?");
}

BOOST_AUTO_TEST_CASE(a_sound_in_delivery_brackets_is_still_a_sound) {
  BOOST_TEST(for_elevenlabs("Ha <<laugh>> ok.") == "Ha [laughs] ok.");
  BOOST_TEST(for_elevenlabs("[[warm]] Hello.") == "[warmly] Hello.");
}

BOOST_AUTO_TEST_CASE(unknown_names_pass_as_free_text_on_a_service_that_accepts_it) {
  BOOST_TEST(for_elevenlabs("<<in a thick scottish accent>> Och aye.") == "[in a thick scottish accent] Och aye.");
}

BOOST_AUTO_TEST_CASE(a_service_without_an_adapter_speaks_only_the_words) {
  ExpressionFormatter plain([] { return std::make_shared<BaseExpressionAdapter>(); }, "plain");
  BOOST_TEST(plain.format(plain.parse("<<warm>> It's [[laugh]] ^^back^^ up.")) == "It's back up.");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(expression_instructions_suite)

BOOST_AUTO_TEST_CASE(teaches_the_universal_names_the_service_performs) {
  auto capabilities = ElevenLabsAudioTagExpressionAdapter().capabilities();
  auto text = expression_instructions(capabilities);
  BOOST_REQUIRE(text);
  BOOST_TEST(text->find("<<warm>>") != std::string::npos);  // Universal, though ElevenLabs says "warmly".
  BOOST_TEST(text->find("[[laugh]]") != std::string::npos);
  BOOST_TEST(text->find("^^word^^") != std::string::npos);
  BOOST_TEST(text->find("[[pause 500]]") != std::string::npos);
  BOOST_TEST(text->find("warmly") == std::string::npos);
  BOOST_TEST(text->find("[[breath]]") == std::string::npos);  // Only with the BREATHE guidance.
}

BOOST_AUTO_TEST_CASE(a_policy_narrows_the_offer_and_adds_guidance) {
  ExpressionPolicy policy;
  policy.delivery = std::vector<std::string>{"calm"};
  policy.sounds = std::vector<std::string>{"sigh"};
  policy.guidance = {expression_guidance::MATCH_STYLE, "Never laugh at bad news."};
  auto text = expression_instructions(ElevenLabsAudioTagExpressionAdapter().capabilities(), policy);
  BOOST_REQUIRE(text);
  BOOST_TEST(text->find("<<calm>>") != std::string::npos);
  BOOST_TEST(text->find("<<excited>>") == std::string::npos);
  BOOST_TEST(text->find("[[sigh]]") != std::string::npos);
  BOOST_TEST(text->find("[[laugh]]") == std::string::npos);
  BOOST_TEST(text->find("Never laugh at bad news.") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(nothing_is_taught_when_the_service_performs_nothing) {
  BOOST_TEST(!expression_instructions(std::nullopt));
  BOOST_TEST(!expression_instructions(ExpressionCapabilities{}));
  BOOST_TEST(expression_policy_warning(std::nullopt, {}).has_value());
}

BOOST_AUTO_TEST_CASE(warns_about_policy_tags_the_service_cannot_perform) {
  ExpressionCapabilities c;
  c.delivery = {{"calm", ""}};
  ExpressionPolicy policy;
  policy.delivery = std::vector<std::string>{"calm", "furious"};
  auto warning = expression_policy_warning(c, policy);
  BOOST_REQUIRE(warning);
  BOOST_TEST(warning->find("<<furious>>") != std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(expressive_services)

BOOST_AUTO_TEST_CASE(tts_speaks_markup_and_shows_clients_the_words) {
  auto tts = std::make_shared<ExpressiveTTS>(true);
  auto result = run_sync(run_test(
      tts, {.frames_to_send = {std::make_shared<LLMFullResponseStartFrame>(),
                               std::make_shared<LLMTextFrame>("<<warm>> It's [[laugh]] ^^back^^ up."),
                               std::make_shared<LLMFullResponseEndFrame>(), std::make_shared<SleepFrame>(0.3)}}));
  BOOST_REQUIRE_EQUAL(tts->spoken.size(), 1u);
  BOOST_TEST(tts->spoken[0] == "[warmly] It's [laughs] BACK up.");
  std::string shown;
  bool metadata_has_expression = false;
  for (auto& f : result.down) {
    if (auto* t = frame_cast<TTSTextFrame>(f)) shown += t->text;
    if (auto* m = frame_cast<TTSMetadataFrame>(f)) metadata_has_expression = m->expression.has_value();
  }
  BOOST_TEST(shown == "It's back up.");
  BOOST_TEST(metadata_has_expression);
}

BOOST_AUTO_TEST_CASE(tts_leaves_tags_alone_unless_expressive) {
  auto tts = std::make_shared<ExpressiveTTS>(false);
  run_sync(run_test(tts, {.frames_to_send = {std::make_shared<LLMFullResponseStartFrame>(),
                                             std::make_shared<LLMTextFrame>("<<warm>> Hello."),
                                             std::make_shared<LLMFullResponseEndFrame>(),
                                             std::make_shared<SleepFrame>(0.3)}}));
  BOOST_REQUIRE_EQUAL(tts->spoken.size(), 1u);
  BOOST_TEST(tts->spoken[0] == "<<warm>> Hello.");
}

BOOST_AUTO_TEST_CASE(llm_is_taught_the_tags_the_tts_service_performs) {
  OpenAILLMOptions options{.api_key = "x"};
  options.llm.system_instruction = "Be brief.";
  options.llm.expression_policy = ExpressionPolicy{};
  auto llm = std::make_shared<OpenAILLMService>(options);
  auto metadata = std::make_shared<TTSMetadataFrame>();
  metadata->expression = ElevenLabsAudioTagExpressionAdapter().capabilities();
  run_sync(run_test(llm, {.frames_to_send = {metadata, std::make_shared<SleepFrame>(0.05)}}));

  LLMContext context(json::array{json::object{{"role", "user"}, {"content", "hi"}}});
  auto system = std::string(llm->build_chat_completion_params(context).at("messages").as_array()[0].as_object()
                                .at("content").as_string());
  BOOST_TEST(system.starts_with("Be brief.\n\nYou can direct how your words are spoken with tags:"));
}

BOOST_AUTO_TEST_CASE(llm_system_instruction_can_be_updated_while_running) {
  OpenAILLMOptions options{.api_key = "x"};
  options.llm.system_instruction = "Be brief.";
  auto llm = std::make_shared<OpenAILLMService>(options);
  auto update = [&](json::object settings) {
    run_sync(run_test(llm, {.frames_to_send = {std::make_shared<LLMUpdateSettingsFrame>(std::move(settings)),
                                               std::make_shared<SleepFrame>(0.05)}}));
    LLMContext context(json::array{json::object{{"role", "user"}, {"content", "hi"}}});
    return llm->build_chat_completion_params(context);
  };
  auto system = [](const json::object& params) {
    return std::string(params.at("messages").as_array()[0].as_object().at("content").as_string());
  };

  auto params = update({{"system_instruction", "Talk like a pirate."}});
  BOOST_TEST(system(params) == "Talk like a pirate.");
  BOOST_TEST(!params.contains("system_instruction"));  // not sent as a request parameter
  BOOST_TEST(system(update({{"system_instruction", 5}})) == "Talk like a pirate.");
  BOOST_TEST(update({{"system_instruction", nullptr}}).at("messages").as_array().size() == 1u);
}

BOOST_AUTO_TEST_CASE(llm_without_a_policy_is_not_taught) {
  OpenAILLMOptions options{.api_key = "x"};
  options.llm.system_instruction = "Be brief.";
  auto llm = std::make_shared<OpenAILLMService>(options);
  auto metadata = std::make_shared<TTSMetadataFrame>();
  metadata->expression = ElevenLabsAudioTagExpressionAdapter().capabilities();
  run_sync(run_test(llm, {.frames_to_send = {metadata, std::make_shared<SleepFrame>(0.05)}}));
  LLMContext context(json::array{json::object{{"role", "user"}, {"content", "hi"}}});
  auto system = std::string(llm->build_chat_completion_params(context).at("messages").as_array()[0].as_object()
                                .at("content").as_string());
  BOOST_TEST(system == "Be brief.");
}

BOOST_AUTO_TEST_SUITE_END()
