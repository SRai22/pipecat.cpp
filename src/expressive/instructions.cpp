#include "pipecat/expressive/instructions.hpp"

#include <algorithm>
#include <format>
#include <functional>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

bool contains(const std::vector<std::string>& v, const std::string& s) { return std::ranges::find(v, s) != v.end(); }

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
  std::string out;
  for (auto& p : parts) out += (out.empty() ? "" : sep) + p;
  return out;
}

/// The names to offer: the policy's, or the core ones, that the service performs. Each is
/// offered with the description the service gives the name it performs it by.
std::vector<ExpressionTerm> offered(const std::optional<std::vector<std::string>>& names,
                                    const std::vector<std::string>& core,
                                    const std::function<std::optional<std::string>(const std::string&)>& performed_name,
                                    const std::vector<ExpressionTerm>& declared) {
  std::vector<ExpressionTerm> out;
  for (auto& name : names ? *names : core) {
    auto performed = performed_name(name);
    if (!performed) continue;
    std::string description;
    for (auto& term : declared)
      if (term.name == *performed) description = term.description;
    out.push_back({name, description});
  }
  return out;
}

/// The terms offered, each written as its tag, as in `<<calm>>` or `[[laugh]]`.
std::string choices(const std::string& kind, const std::vector<ExpressionTerm>& terms, const std::string& open,
                    const std::string& close) {
  std::vector<std::string> listed;
  for (auto& t : terms) {
    auto tag = open + t.name + close;
    listed.push_back(t.description.empty() ? tag : tag + " (" + t.description + ")");
  }
  return std::format(
      "Use only these {}, written exactly as listed: {}. Any other word in a tag is ignored, so if none fits, write "
      "no tag.",
      kind, join(listed, ", "));
}

bool has_preset(const ExpressionPolicy& policy, const char* preset) { return contains(policy.guidance, preset); }

std::optional<std::string> tags_section(const std::optional<ExpressionCapabilities>& capabilities,
                                        const ExpressionPolicy& policy) {
  if (!capabilities) return std::nullopt;
  std::vector<std::string> tags;

  std::vector<ExpressionTerm> delivery;
  for (auto& term : offered(policy.delivery, core_deliveries(),
                            [&](const std::string& n) { return capabilities->delivery_name(n); }, capabilities->delivery))
    if (term.name != NEUTRAL_DELIVERY) delivery.push_back(term);  // Taught on its own, as the return to baseline.
  if (!delivery.empty()) {
    tags.push_back(
        "- <<delivery>> at the start of a sentence speaks it, and the sentences after it, with that delivery, until "
        "the next delivery tag. <<neutral>> returns to your normal voice. " +
        choices("deliveries", delivery, "<<", ">>"));
    // A real span shows that its delivery comes before the colon and the words to speak after it.
    std::string example = SLOW_DELIVERY;
    if (std::ranges::none_of(delivery, [](const ExpressionTerm& t) { return t.name == SLOW_DELIVERY; }))
      example = delivery.front().name;
    tags.push_back(std::format(
        "- <<{0}: A B 7>> speaks just the words after the colon, A B 7, with the delivery before it, {0}, on top of "
        "the delivery around them, and then goes back to it. Keep it to a few words.",
        example));
  }

  // A breath is offered by default only to a policy that asks for breaths.
  std::vector<std::string> core;
  for (auto& s : core_sounds())
    if (s != "breath" || has_preset(policy, expression_guidance::BREATHE)) core.push_back(s);
  auto sounds = offered(policy.sounds, core, [&](const std::string& n) { return capabilities->sound_name(n); },
                        capabilities->sounds);
  if (!sounds.empty()) tags.push_back("- [[sound]] makes a sound at that point. " + choices("sounds", sounds, "[[", "]]"));

  if (capabilities->emphasis) tags.push_back("- ^^word^^ stresses a word.");
  if (capabilities->pause_range_ms) tags.push_back("- [[pause 500]] pauses for about that many milliseconds.");
  if (tags.empty()) return std::nullopt;
  return "You can direct how your words are spoken with tags:\n" + join(tags, "\n");
}

/// The policy's tags the service can't perform, each as it would be written.
std::optional<std::string> perception_section(const std::optional<PerceptionCapabilities>& perception) {
  if (!perception || perception->signals.empty()) return std::nullopt;
  std::string signals;
  for (auto& term : perception->signals) {
    std::string line;
    if (term.labels.empty()) {
      auto description = term.description.empty() ? std::string("a measure") : term.description;
      while (!description.empty() && description.back() == '.') description.pop_back();
      line = "- " + term.name + ": " + description + ".";
    } else {
      line = "- " + term.name + ": " + join(term.labels, ", ") + ".";
      if (!term.description.empty()) line += " " + term.description;
    }
    signals += (signals.empty() ? "" : "\n") + line;
  }
  // No example reading: an LLM shown one, even with placeholders, learns to write readings of its own.
  return "RCS readings (the user's input, never your output):\n"
         "A user message may start with an RCS reading of how the user sounded, in parentheses, "
         "each signal in square brackets with its likeliest labels and how sure the reading is, "
         "from 0 to 1, or with a measure. Readings appear ONLY in the user's messages, added by a "
         "separate system, never by you: a reading is part of the user's input and never part of "
         "your output. It is context about their words, not words they said. It can be wrong, so "
         "weigh it against their words. A reading below 0.5 is a guess: don't act on it. The "
         "signals are:\n" +
         signals;
}

std::vector<std::string> left_out(const ExpressionCapabilities& capabilities, const ExpressionPolicy& policy) {
  std::vector<std::string> tags;
  // Every service returns to its baseline: neutral is taught on its own.
  if (policy.delivery)
    for (auto& n : *policy.delivery)
      if (n != NEUTRAL_DELIVERY && !capabilities.delivery_name(n)) tags.push_back("<<" + n + ">>");
  if (policy.sounds)
    for (auto& n : *policy.sounds)
      if (!capabilities.sound_name(n)) tags.push_back("[[" + n + "]]");
  return tags;
}

}  // namespace

std::optional<std::string> expression_instructions(const std::optional<ExpressionCapabilities>& capabilities,
                                                   const ExpressionPolicy& policy,
                                                   const std::optional<PerceptionCapabilities>& perception) {
  auto tags = tags_section(capabilities, policy);
  auto reading = perception_section(perception);
  if (!tags && !reading) return std::nullopt;
  std::vector<std::string> parts;
  // The opening names the standard that the readings belong to; tags alone need no introduction.
  if (reading) parts.push_back("This conversation uses RCS, the Real-time Context Standard, for context beyond plain text.");
  if (reading) parts.push_back(*reading);
  if (tags) parts.push_back(*tags);
  // The presets are about tags, so an LLM taught none isn't given them.
  if (tags && !policy.guidance.empty()) parts.push_back(join(policy.guidance, "\n"));
  return join(parts, "\n\n");
}

std::optional<std::string> expression_policy_warning(const std::optional<ExpressionCapabilities>& capabilities,
                                                     const ExpressionPolicy& policy) {
  if (!capabilities || !tags_section(capabilities, policy))
    return "the TTS service performs none of the expression policy's tags, so they and its guidance presets aren't "
           "taught";
  if (auto missing = left_out(*capabilities, policy); !missing.empty())
    return "the TTS service can't perform " + join(missing, ", ") + " from the expression policy, so they aren't offered";
  return std::nullopt;
}

}  // namespace pipecat
