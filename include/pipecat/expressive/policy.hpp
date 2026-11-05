// The developer's policy for expressive conversation: which tags an LLM is offered, and when to use them.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Guidance presets for ExpressionPolicy::guidance. Each is a short paragraph on one aspect
/// of delivery, written to combine with the others and with the developer's own lines.
/// Presets are about writing tags, so an LLM taught none isn't given them.
namespace expression_guidance {

/// Answer in the user's mood and energy, but stay calm with hostility.
inline constexpr const char* MATCH_STYLE =
    "Let your voice match the user's mood and energy: be excited for their good news, "
    "sympathetic with their bad news, and laugh when they say something funny. If they "
    "are hostile, stay calm instead of matching it. Most sentences need no tag.";

/// Say just what the user may need to write down slowly, in a span. For a service that performs `slow`.
inline constexpr const char* SLOW_FOR_DETAILS =
    "When you give the user something to write down, such as a code, a phone number or an "
    "email address, say just that slowly: Your code is <<slow: A B 7 4 9>>. Anything else?";

/// Take an audible breath before a long or difficult sentence now and then, at most once a reply.
/// For a service that performs a breath.
inline constexpr const char* BREATHE =
    "Now and then, take an audible breath before a sentence that is long, carries hard news "
    "or starts a careful explanation, as a person on the phone does. At most one breath a "
    "reply, and most replies need none: rarely before a short or routine sentence, never by "
    "habit at the start of every reply, and never right after another sound.";

}  // namespace expression_guidance

struct ExpressionPolicy {
  /// Lines on when and how much to express (the presets above or the developer's own),
  /// joined in order so a later line can refine an earlier one.
  std::vector<std::string> guidance;
  /// The deliveries to offer by their universal names; unset offers the core ones. A name
  /// that isn't universal, such as an accent, is offered as written. Those the TTS service
  /// can't perform are left out, with a warning.
  std::optional<std::vector<std::string>> delivery;
  /// The sounds to offer, as `delivery` offers deliveries. Unset offers the core ones, and a
  /// breath only with the BREATHE guidance.
  std::optional<std::vector<std::string>> sounds;
};

}  // namespace pipecat
