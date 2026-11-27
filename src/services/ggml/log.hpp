// What the llama.cpp and whisper.cpp services share: ggml's log goes to pipecat's.
#pragma once

#include <string>

#include "ggml.h"

#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// A ggml_log_callback for `llama_log_set` and `whisper_log_set`. Keeps warnings and errors: the rest is
/// pages of model details.
inline void ggml_log_to_pipecat(ggml_log_level level, const char* text, void*) {
  if (level != GGML_LOG_LEVEL_WARN && level != GGML_LOG_LEVEL_ERROR) return;
  std::string line(text);
  while (!line.empty() && (line.back() == '\n' || line.back() == ' ')) line.pop_back();
  if (line.empty()) return;
  if (level == GGML_LOG_LEVEL_ERROR)
    logger::error("ggml: {}", line);
  else
    logger::warning("ggml: {}", line);
}

}  // namespace pipecat
