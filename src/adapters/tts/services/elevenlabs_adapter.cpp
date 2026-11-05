#include "pipecat/adapters/tts/services/elevenlabs_adapter.hpp"

#include <algorithm>
#include <cctype>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

// The audio tags in ElevenLabs' prompting guide for Eleven v3 and v4, and a short breath, sorted into
// sounds made at one point and deliveries that last. Multi-word deliveries such as accents aren't
// listed; written in a tag, they're passed on as free text.
const std::vector<ExpressionTerm>& audio_tag_sounds() {
  static const std::vector<ExpressionTerm> terms{
      {"laughs", ""},          {"laughs harder", ""},   {"starts laughing", ""}, {"laughing", ""},
      {"wheezing", "a wheezing laugh"}, {"giggles", ""}, {"giggling", ""},       {"chuckles", ""},
      {"snorts", ""},          {"sighs", ""},           {"sighing", ""},         {"exhales", ""},
      {"exhales sharply", ""}, {"inhales deeply", ""},  {"short breath", ""},    {"clears throat", ""},
      {"gulps", ""},           {"swallows", ""},        {"woo", "an excited whoop"},
      {"applause", "sound effect"}, {"clapping", "sound effect"}, {"gunshot", "sound effect"},
      {"explosion", "sound effect"}, {"fart", "sound effect"}};
  return terms;
}

std::vector<ExpressionTerm> audio_tag_delivery() {
  std::vector<ExpressionTerm> terms{
      {"happy", ""},        {"excited", ""},      {"delighted", ""},   {"amazed", ""},       {"impressed", ""},
      {"surprised", ""},    {"curious", ""},      {"questioning", ""}, {"thoughtful", ""},   {"warmly", ""},
      {"sympathetic", ""},  {"reassuring", ""},   {"professional", ""}, {"cautiously", ""},  {"nervously", ""},
      {"sheepishly", ""},   {"sad", ""},          {"crying", "speaking while crying"}, {"desperately", ""},
      {"panicking", ""},    {"frustrated", ""},   {"annoyed", ""},     {"angry", ""},        {"appalled", ""},
      {"dismissive", ""},   {"sarcastic", ""},    {"deadpan", ""},     {"mischievously", ""}, {"dramatically", ""},
      {"cute", ""},         {"whispers", "speaking in a whisper"}, {"muttering", "speaking under one's breath"},
      {"singing", ""}};
  for (auto& t : speed_deliveries()) terms.push_back(t);
  return terms;
}

const std::vector<std::pair<std::string, std::string>>& speed_tags() {
  static const std::vector<std::pair<std::string, std::string>> tags{{SLOW_DELIVERY, "slowly"}, {FAST_DELIVERY, "quickly"}};
  return tags;
}

}  // namespace

std::vector<std::string> delivery_tags(const std::optional<std::vector<std::string>>& delivery,
                                       const std::vector<std::pair<std::string, std::string>>& renames) {
  std::vector<std::string> tags;
  if (!delivery) return tags;
  for (auto& name : *delivery) {
    if (name == EMPHASIS_DELIVERY) continue;
    auto it = std::ranges::find_if(renames, [&](auto& r) { return r.first == name; });
    tags.push_back(it != renames.end() ? it->second : name);
  }
  return tags;
}

std::optional<ExpressionCapabilities> ElevenLabsAudioTagExpressionAdapter::capabilities() const {
  ExpressionCapabilities c;
  c.sounds = audio_tag_sounds();
  c.delivery = audio_tag_delivery();
  c.allows_free_text_sounds = true;
  c.allows_free_text_delivery = true;
  c.pause_range_ms = std::make_pair(100, 3000);
  c.emphasis = true;
  c.delivery_vocabulary = {
      {"calm", {"calm", "reassuring"}},
      {"apologetic", {"apologetic", "sheepishly"}},
      {"warm", {"warmly"}},
      {"excited", {"excited", "delighted"}},
      {"grateful", {"grateful", "warmly"}},
      {"confident", {"confident", "professional"}},
      {"cautious", {"cautiously"}},
      {"nervous", {"nervously"}},
      {"sheepish", {"sheepishly"}},
      {"desperate", {"desperately"}},
      {"panicked", {"panicking"}},
      {"mischievous", {"mischievously"}},
      {"dramatic", {"dramatically"}},
      {"whispering", {"whispers"}},
  };
  c.sound_vocabulary = {
      {"laugh", {"laughs", "laughing"}},
      {"chuckle", {"chuckles"}},
      {"sigh", {"sighs", "sighing"}},
      {"breath", {"quick breath"}},
      // A policy that leaves out a kind's own name gets its next best.
      {"light breath", {"quick breath", "short breath"}},
      {"deep breath", {"deep breath", "inhales deeply"}},
      {"exhale", {"exhales softly", "exhales"}},
      {"laugh harder", {"laughs harder"}},
      {"start laughing", {"starts laughing"}},
      {"wheeze", {"wheezing"}},
      {"giggle", {"giggles", "giggling"}},
      {"snort", {"snorts"}},
      {"sharp exhale", {"exhales sharply"}},
      {"clear throat", {"clears throat"}},
      {"gulp", {"gulps"}},
      {"swallow", {"swallows"}},
  };
  return c;
}

std::string ElevenLabsAudioTagExpressionAdapter::format_text(
    const std::string& text, const std::vector<std::string>& delivery,
    const std::optional<std::vector<std::string>>& previous_delivery) const {
  std::string out = text;
  if (std::ranges::find(delivery, EMPHASIS_DELIVERY) != delivery.end())
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return std::toupper(c); });
  auto tags = delivery_tags(delivery, speed_tags());
  if (!tags.empty() && tags != delivery_tags(previous_delivery, speed_tags())) {
    std::string prefix;
    for (auto& t : tags) prefix += "[" + t + "] ";
    out = prefix + out;
  }
  return out;
}

std::string ElevenLabsAudioTagExpressionAdapter::format_sound(const std::string& name) const {
  // Set apart so its alignment times it as a word of its own.
  return " [" + name + "] ";
}

std::string ElevenLabsAudioTagExpressionAdapter::format_pause(int duration_ms) const {
  return duration_ms < 1000 ? " [short pause] " : " [long pause] ";
}

}  // namespace pipecat
