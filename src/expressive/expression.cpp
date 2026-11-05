#include "pipecat/expressive/expression.hpp"

#include <algorithm>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

const std::vector<std::string>& universal_deliveries() {
  static const std::vector<std::string> names{
    "affectionate", "agitated", "alarmed", "amazed", "amused", "angry", "annoyed", "anticipating",
    "anxious", "apologetic", "appalled", "ashamed", "bored", "calm", "cautious", "compassionate",
    "confident", "confused", "contemplative", "contemptuous", "content", "crying", "curious",
    "cute", "deadpan", "dejected", "delighted", "depressed", "desperate", "determined",
    "disappointed", "disdainful", "disgusted", "dismissive", "distant", "doubtful", "dramatic",
    "elated", "embarrassed", "empathetic", "encouraging", "enthusiastic", "envious", "euphoric",
    "excited", "fast", "fearful", "flirtatious", "frustrated", "grateful", "guilty", "happy",
    "hesitant", "hopeful", "hurt", "hysterical", "impressed", "indifferent", "insecure", "ironic",
    "jealous", "lonely", "loud", "mad", "melancholic", "mischievous", "mocking", "moved",
    "muttering", "mysterious", "nervous", "nostalgic", "optimistic", "outraged", "panicked",
    "peaceful", "pessimistic", "playful", "professional", "proud", "questioning", "reassuring",
    "regretful", "rejected", "relaxed", "relieved", "resigned", "sad", "sarcastic", "satisfied",
    "scared", "screaming", "serene", "serious", "sheepish", "shouting", "sincere", "singing",
    "skeptical", "slow", "soft", "somber", "stern", "surprised", "sympathetic", "thoughtful",
    "threatened", "tired", "triumphant", "trusting", "uncertain", "unhappy", "upset", "urgent",
    "warm", "whispering", "wistful", "worried",
  };
  return names;
}

const std::vector<std::string>& universal_sounds() {
  static const std::vector<std::string> names{
    "breath", "burp", "cackle", "chuckle", "clear throat", "cough", "cry", "deep breath", "exhale",
    "gasp", "giggle", "groan", "growl", "grunt", "gulp", "hiccup", "hiss", "huff", "hum", "inhale",
    "laugh", "laugh harder", "light breath", "lip smack", "moan", "pant", "scoff", "sharp exhale",
    "shriek", "shush", "sigh", "sneeze", "sniff", "sniffle", "snore", "snort", "sob",
    "start laughing", "swallow", "tongue click", "um", "wheeze", "whimper", "whistle", "woo",
    "yawn",
  };
  return names;
}

const std::vector<std::string>& core_deliveries() {
  static const std::vector<std::string> names{"calm",     "sympathetic", "apologetic", "warm", "excited", "surprised",
                                              "sad",      "grateful",    "curious",    "confident", "slow",    "fast"};
  return names;
}

const std::vector<std::string>& core_sounds() {
  static const std::vector<std::string> names{"laugh", "chuckle", "sigh", "breath"};
  return names;
}

std::vector<ExpressionTerm> speed_deliveries() {
  return {{SLOW_DELIVERY, "to say something carefully, such as a number, a code or an address"},
          {FAST_DELIVERY, "to say something in passing"}};
}

namespace {

std::optional<std::string> performed_name(const std::string& name, const std::vector<ExpressionTerm>& terms,
                                          const std::map<std::string, std::vector<std::string>>& vocabulary,
                                          bool free_text) {
  auto declared = [&](const std::string& candidate) {
    return std::ranges::any_of(terms, [&](const ExpressionTerm& t) { return t.name == candidate; });
  };
  // A universal name is performed by its first name in the vocabulary the service performs, else by itself.
  std::vector<std::string> candidates;
  if (auto it = vocabulary.find(name); it != vocabulary.end()) candidates = it->second;
  candidates.push_back(name);
  for (auto& candidate : candidates)
    if (free_text || declared(candidate)) return candidate;
  return std::nullopt;
}

}  // namespace

std::optional<std::string> ExpressionCapabilities::delivery_name(const std::string& name) const {
  return performed_name(name, delivery, delivery_vocabulary, allows_free_text_delivery);
}

std::optional<std::string> ExpressionCapabilities::sound_name(const std::string& name) const {
  return performed_name(name, sounds, sound_vocabulary, allows_free_text_sounds);
}

}  // namespace pipecat
