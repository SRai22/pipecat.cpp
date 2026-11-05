// How a TTS service performs expression tags.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "pipecat/expressive/expression.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Formats expression for one TTS service, the way an LLM adapter formats a context. The base
/// performs nothing, so a service without one speaks only the words.
///
/// Its capabilities are what the service can perform: the service broadcasts them at start and
/// formats tags by them. The service calls the adapter only with what they say it supports (other
/// delivery is taken off the words first, other sounds are never formatted), and each name
/// reaches the adapter as the service's own, so `warm` reaches ElevenLabs' adapter as `warmly`.
/// Markup is set apart from the words by spaces.
class BaseExpressionAdapter {
 public:
  virtual ~BaseExpressionAdapter() = default;

  /// What the service can perform, or nullopt for nothing.
  virtual std::optional<ExpressionCapabilities> capabilities() const { return std::nullopt; }

  /// Formats words to speak in their `delivery` (the service's names, empty for the baseline).
  /// `previous_delivery` is the delivery of the words before them in the response, or nullopt for
  /// its first words, so markup can be emitted only where the delivery changes.
  virtual std::string format_text(const std::string& text, const std::vector<std::string>& delivery,
                                  const std::optional<std::vector<std::string>>& previous_delivery) const {
    return text;
  }
  /// Closes a sentence's request, given the delivery its last words are spoken in.
  virtual std::string format_end(const std::vector<std::string>& delivery) const { return {}; }
  /// Formats a supported sound, by the service's name for it, at its place in the text.
  virtual std::string format_sound(const std::string& name) const { return {}; }
  /// Formats a pause, within the service's pause range, at its place in the text.
  virtual std::string format_pause(int duration_ms) const { return {}; }
};

/// A delivery's names as a provider's tags, for an adapter that writes each as one. Emphasis is
/// left out, since such a provider stresses words its own way. `renames` maps a name to the
/// provider's tag for it, such as `slow` to `slowly`.
std::vector<std::string> delivery_tags(const std::optional<std::vector<std::string>>& delivery,
                                       const std::vector<std::pair<std::string, std::string>>& renames);

}  // namespace pipecat
