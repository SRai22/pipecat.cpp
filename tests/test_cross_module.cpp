// Frames and bus messages crossing a shared-module boundary. The module is built with hidden visibility, so
// without key functions it would carry its own type_info. MSVC and libstdc++ compare type_info by name, so
// the cast tests pass either way there; the address test below is the regression guard (Linux shared
// builds), together with the CI check that libpipecat.a defines each frame's type_info once.
#include <boost/test/unit_test.hpp>

#include "cross_module/cross_module.hpp"

using namespace pipecat;

BOOST_AUTO_TEST_SUITE(cross_module)

BOOST_AUTO_TEST_CASE(frames_made_in_the_module_cast_in_the_executable) {
  auto frames = cross_module_make_frames();
  BOOST_REQUIRE_EQUAL(frames.size(), 4u);

  auto* text = frame_cast<TextFrame>(frames[0]);
  BOOST_REQUIRE(text);
  BOOST_TEST(text->text == "hello");
  BOOST_TEST(is<DataFrame>(frames[0]));
  BOOST_TEST(!is<SystemFrame>(frames[0]));

  auto* audio = frame_cast<AudioRawFrame>(frames[1]);
  BOOST_REQUIRE(audio);
  BOOST_TEST(audio->sample_rate == 16000);
  BOOST_TEST(is<InputAudioRawFrame>(frames[1]));
  BOOST_TEST(is<SystemFrame>(frames[1]));

  BOOST_TEST(is<EndFrame>(frames[2]));
  BOOST_TEST(is<ControlFrame>(frames[2]));

  auto tts = frame_ptr_cast<TTSTextFrame>(frames[3]);
  BOOST_REQUIRE(tts);
  BOOST_TEST(tts->context_id.value_or("") == "ctx");
  BOOST_TEST(is<AggregatedTextFrame>(frames[3]));
  BOOST_TEST(is<TextFrame>(frames[3]));
  BOOST_TEST(std::string(frames[3]->type_name()) == "TTSTextFrame");
}

BOOST_AUTO_TEST_CASE(frames_made_in_the_executable_cast_in_the_module) {
  auto tts = std::make_shared<TTSTextFrame>("spoken", TextType::SENTENCE);
  BOOST_TEST(cross_module_classify(std::make_shared<TextFrame>("hi")) == "Data,Text");
  BOOST_TEST(cross_module_classify(tts) == "Data,Text,AggregatedText,TTSText");
  BOOST_TEST(cross_module_classify(std::make_shared<InputAudioRawFrame>(std::string(4, '\0'), 16000, 1)) ==
             "System,AudioRaw,InputAudioRaw");
  BOOST_TEST(cross_module_classify(std::make_shared<EndFrame>()) == "Control,End");
}

BOOST_AUTO_TEST_CASE(clones_keep_their_type_across_the_boundary) {
  auto original = std::make_shared<TTSTextFrame>("spoken", TextType::SENTENCE);
  original->context_id = "ctx";
  auto copy = cross_module_clone(original);
  auto tts = frame_ptr_cast<TTSTextFrame>(copy);
  BOOST_REQUIRE(tts);
  BOOST_TEST(tts->text == "spoken");
  BOOST_TEST(tts->context_id.value_or("") == "ctx");
  BOOST_TEST(copy->id == original->id);
}

BOOST_AUTO_TEST_CASE(bus_messages_cast_on_both_sides) {
  auto from_module = cross_module_make_message();
  auto* end = message_cast<BusEndMessage>(from_module);
  BOOST_REQUIRE(end);
  BOOST_TEST(end->reason.value_or("") == "done");
  BOOST_TEST(message_cast<BusDataMessage>(from_module) != nullptr);
  BOOST_TEST(message_cast<BusSystemMessage>(from_module) == nullptr);

  BOOST_TEST(cross_module_classify_message(std::make_shared<BusCancelMessage>("exe")) == "System,Cancel");
  BOOST_TEST(cross_module_classify_message(std::make_shared<BusEndMessage>("exe")) == "Data,End");
}

// MSVC gives each module its own RTTI descriptors, and a static pipecat is copied into each module, so the
// addresses can only match for a shared pipecat outside Windows.
#if !defined(_WIN32) && !defined(PIPECAT_STATIC_DEFINE)
BOOST_AUTO_TEST_CASE(one_type_info_per_frame_type_in_the_process) {
  BOOST_TEST(&cross_module_text_frame_type() == &typeid(TextFrame));
}
#endif

BOOST_AUTO_TEST_SUITE_END()
