// The model cases need PIPECAT_TEST_WHISPER_MODEL (a ggml-*.bin file with English) and PIPECAT_TEST_WHISPER_WAV
// (whisper.cpp's samples/jfk.wav, 16 kHz mono); they are skipped without them.
#include <boost/test/unit_test.hpp>

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#include "pipecat/services/whispercpp/stt.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace utf = boost::unit_test;

namespace {

boost::test_tools::assertion_result have_files(utf::test_unit_id) {
  return std::getenv("PIPECAT_TEST_WHISPER_MODEL") && std::getenv("PIPECAT_TEST_WHISPER_WAV");
}

struct Heard {
  std::string text;
  size_t errors = 0;
};

Heard transcribe(std::shared_ptr<WhisperCppModel> model, std::string pcm) {
  RunTestOptions options;
  options.frames_to_send = {std::make_shared<VADUserStartedSpeakingFrame>(0.2),
                            std::make_shared<InputAudioRawFrame>(std::move(pcm), 16000, 1),
                            std::make_shared<VADUserStoppedSpeakingFrame>(0.2)};
  auto stt = std::make_shared<WhisperCppSTTService>(WhisperCppSTTOptions{.model = std::move(model)});
  auto result = run_sync(run_test(stt, std::move(options)));
  Heard heard;
  for (auto& f : result.down)
    if (auto* t = frame_cast<TranscriptionFrame>(f)) heard.text += t->text;
  for (auto& f : result.up)
    if (frame_cast<ErrorFrame>(f)) ++heard.errors;
  return heard;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(whispercpp_stt)

BOOST_AUTO_TEST_CASE(a_missing_model_file_is_an_error) {
  BOOST_CHECK_THROW(WhisperCppModel::load("/no/such/model.bin"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(transcribes_a_speech_segment, *utf::precondition(have_files)) {
  auto model = WhisperCppModel::load(std::getenv("PIPECAT_TEST_WHISPER_MODEL"));
  std::ifstream in(std::getenv("PIPECAT_TEST_WHISPER_WAV"), std::ios::binary);
  std::string wav{std::istreambuf_iterator<char>(in), {}};
  auto data = wav.find("data");
  BOOST_REQUIRE(data != std::string::npos);

  auto speech = transcribe(model, wav.substr(data + 8));
  BOOST_CHECK_EQUAL(speech.errors, 0u);
  BOOST_CHECK_MESSAGE(speech.text.find("your country") != std::string::npos, speech.text);
}

BOOST_AUTO_TEST_SUITE_END()
