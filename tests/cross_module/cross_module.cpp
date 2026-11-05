#include "cross_module.hpp"

using namespace pipecat;

namespace {

void add_if(std::string& out, bool matches, const char* name) {
  if (!matches) return;
  if (!out.empty()) out += ",";
  out += name;
}

}  // namespace

std::vector<FramePtr> cross_module_make_frames() {
  auto tts = std::make_shared<TTSTextFrame>("spoken", TextType::SENTENCE);
  tts->context_id = "ctx";
  return {std::make_shared<TextFrame>("hello"), std::make_shared<InputAudioRawFrame>(std::string(320, '\0'), 16000, 1),
          std::make_shared<EndFrame>(), tts};
}

std::string cross_module_classify(const FramePtr& frame) {
  std::string out;
  add_if(out, is<SystemFrame>(frame), "System");
  add_if(out, is<DataFrame>(frame), "Data");
  add_if(out, is<ControlFrame>(frame), "Control");
  add_if(out, is<TextFrame>(frame), "Text");
  add_if(out, is<AggregatedTextFrame>(frame), "AggregatedText");
  add_if(out, is<TTSTextFrame>(frame), "TTSText");
  add_if(out, is<AudioRawFrame>(frame), "AudioRaw");
  add_if(out, is<InputAudioRawFrame>(frame), "InputAudioRaw");
  add_if(out, is<EndFrame>(frame), "End");
  return out;
}

FramePtr cross_module_clone(const FramePtr& frame) {
  return frame->clone();
}

BusMessagePtr cross_module_make_message() {
  return std::make_shared<BusEndMessage>("module", "done");
}

std::string cross_module_classify_message(const BusMessagePtr& message) {
  std::string out;
  add_if(out, message_cast<BusDataMessage>(message) != nullptr, "Data");
  add_if(out, message_cast<BusSystemMessage>(message) != nullptr, "System");
  add_if(out, message_cast<BusEndMessage>(message) != nullptr, "End");
  add_if(out, message_cast<BusCancelMessage>(message) != nullptr, "Cancel");
  return out;
}

const std::type_info& cross_module_text_frame_type() {
  return typeid(TextFrame);
}
