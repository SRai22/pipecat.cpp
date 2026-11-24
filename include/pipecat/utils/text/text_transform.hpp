// A rewrite applied to text of a given type.
#pragma once

#include <functional>
#include <string>

#include "pipecat/utils/asyncio.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Rewrites text of a given type: `(text, text_type) -> text`. Where it is registered decides who sees the
/// rewrite: on a TTS service it reaches the synthesizer only, and the context keeps the text as the LLM
/// wrote it.
using TextTransform = std::function<Awaitable<std::string>(std::string text, std::string text_type)>;

}  // namespace pipecat
