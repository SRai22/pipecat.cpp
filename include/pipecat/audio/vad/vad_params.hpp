#pragma once

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

inline constexpr float VAD_CONFIDENCE = 0.7f;
inline constexpr float VAD_START_SECS = 0.2f;
inline constexpr float VAD_STOP_SECS = 0.2f;
inline constexpr float VAD_MIN_VOLUME = 0.6f;

/// Voice activity detection parameters.
struct VADParams {
  float confidence = VAD_CONFIDENCE;  ///< Minimum confidence to count a frame as voice.
  float start_secs = VAD_START_SECS;  ///< Voice needed before confirming speech start.
  float stop_secs = VAD_STOP_SECS;    ///< Silence needed before confirming speech stop.
  float min_volume = VAD_MIN_VOLUME;  ///< Minimum volume to count a frame as voice.
};

}  // namespace pipecat
