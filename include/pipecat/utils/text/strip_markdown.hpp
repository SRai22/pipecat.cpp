// Removes Markdown formatting symbols that have no spoken equivalent, before TTS synthesis.
#pragma once

#include <string>

#include "pipecat/utils/text/text_transform.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Strips bold/italic markers, backtick code spans (their content is kept), fenced code blocks (removed),
/// ATX headers, list bullets, blockquote markers and horizontal rules. Struck-through text goes with its
/// markers. A link or image becomes its label or alt text unless `strip_urls` is off. An asterisk that is
/// content stays: between digits (`2*3`), escaped (`\*`), or alone between spaces (`Press * then #`).
std::string strip_markdown(std::string text, bool strip_urls = true);

/// `strip_markdown` as a transform to register with `TTSServiceOptions::text_transforms`.
TextTransform strip_markdown_transform(bool strip_urls = true);

}  // namespace pipecat
