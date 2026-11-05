// ElevenLabs expression adapter: Eleven v3 and v4 audio tags.
#pragma once

#include "pipecat/adapters/tts/base_expression_adapter.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Formats expression tags as audio tags, such as `[excited]` or `[laughs]`, written in free text:
/// the terms listed are the ones in ElevenLabs' prompting guide, and others described in a few
/// words work too. Emphasis is written in capitals. A delivery tag is written where the delivery
/// changes; there is no tag for the voice's baseline, so a return to it writes none. Slow and
/// fast are `[slowly]` and `[quickly]`. `<break>` isn't supported, so a pause is a short or long
/// pause cue, which is approximate.
class ElevenLabsAudioTagExpressionAdapter : public BaseExpressionAdapter {
 public:
  std::optional<ExpressionCapabilities> capabilities() const override;
  std::string format_text(const std::string& text, const std::vector<std::string>& delivery,
                          const std::optional<std::vector<std::string>>& previous_delivery) const override;
  std::string format_sound(const std::string& name) const override;
  std::string format_pause(int duration_ms) const override;
};

}  // namespace pipecat
