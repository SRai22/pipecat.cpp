// Expression capabilities: what a TTS service can perform (expressive conversation).
//
// An LLM writes expression into its reply as inline tags: `[[name]]` for a sound or
// silence at one point, `<<name>>` for the delivery of the words after it,
// `<<name: words>>` for the delivery of just those words, and `^^word^^` to stress a
// word. A delivery lasts until the next delivery tag or the end of the response, and
// `<<neutral>>` returns to the voice's baseline. For example:
//
//   <<warm>> It's [[laugh]] ^^back^^ up. [[pause 300]] Your code is <<slow: A B 7>>.
//
// A TTS service declares what it can perform with ExpressionCapabilities and broadcasts
// them at start in a TTSMetadataFrame, so the LLM can be told which tags to write.
// Pipecat names every delivery and sound the services perform the same way on each, the
// universal names; a universal name in a tag is sent to each service by its own name
// for it, such as ElevenLabs' `warmly`.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Returns to the voice's baseline. Part of the protocol, so a delivery whatever a service declares.
inline constexpr const char* NEUTRAL_DELIVERY = "neutral";
/// The delivery of stressed words, written `^^words^^`.
inline constexpr const char* EMPHASIS_DELIVERY = "emphasis";
/// Slows the words down or speeds them up. Every service that performs speed names them the same.
inline constexpr const char* SLOW_DELIVERY = "slow";
inline constexpr const char* FAST_DELIVERY = "fast";

/// Every universal delivery name, an adjective each.
const std::vector<std::string>& universal_deliveries();
/// Every universal sound name, a base word each.
const std::vector<std::string>& universal_sounds();
/// What an LLM is taught when its policy names none.
const std::vector<std::string>& core_deliveries();
const std::vector<std::string>& core_sounds();

/// One sound or delivery a TTS service can perform.
struct ExpressionTerm {
  /// The name the service performs it by, such as "laughter" or "cheerful".
  std::string name;
  /// A short line on when to use it, or empty.
  std::string description;
};

/// Slow and fast, as a service that performs them declares them.
std::vector<ExpressionTerm> speed_deliveries();

/// The expression tags a TTS service can perform. The LLM is taught these by their
/// universal names, and tags outside them are left out of the service's speech.
struct ExpressionCapabilities {
  /// Sounds the service can make at one point, by its own names.
  std::vector<ExpressionTerm> sounds;
  /// Deliveries the service can apply to the words that follow, by its own names.
  std::vector<ExpressionTerm> delivery;
  /// Whether the service also accepts sounds / deliveries outside the lists, described in a few words.
  bool allows_free_text_sounds = false;
  bool allows_free_text_delivery = false;
  /// The shortest and longest pause the service can make, in milliseconds; unset when it can't pause.
  std::optional<std::pair<int, int>> pause_range_ms;
  /// Whether the service can stress words marked `^^word^^`.
  bool emphasis = false;
  /// The names the service performs universal deliveries and sounds by, best first, where they
  /// differ from the universal names, such as {"warm": {"content", "happy"}}. A universal name
  /// written in a tag is sent by the first of these the service performs. A name left out is
  /// performed by its own, when the service declares it or accepts free text.
  std::map<std::string, std::vector<std::string>> delivery_vocabulary;
  std::map<std::string, std::vector<std::string>> sound_vocabulary;

  /// The name the service performs a delivery / sound by, or nullopt when it can't.
  std::optional<std::string> delivery_name(const std::string& name) const;
  std::optional<std::string> sound_name(const std::string& name) const;
};

}  // namespace pipecat
