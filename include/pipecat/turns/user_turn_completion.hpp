// Turn completion markers, the instructions that ask for them, and their configuration.
//
// An LLM starts each response with a marker, which `LLMTurnCompletionExtension` reads and reports so
// a stop strategy can decide whether the user was done.
#pragma once

#include <array>
#include <optional>
#include <string>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Fill level tracks how much of the user's turn has arrived: full is a finished turn, half is a turn cut
/// off mid-thought, empty is a user who hasn't started answering. Each is one token in the major
/// tokenizers, which matters because the complete marker is generated before any speakable text.
inline constexpr const char* USER_TURN_COMPLETE_MARKER = "\xE2\x97\x8F";          // U+25CF: the turn is complete
inline constexpr const char* USER_TURN_INCOMPLETE_SHORT_MARKER = "\xE2\x97\x90";  // U+25D0: the user continues soon
inline constexpr const char* USER_TURN_INCOMPLETE_LONG_MARKER = "\xE2\x97\x8B";   // U+25CB: the user needs more time

/// Markers, instructions, timeouts and re-prompts applied to the LLM.
struct UserTurnCompletionConfig {
  /// Custom instructions; the default ones are rendered from the markers.
  std::optional<std::string> instructions;
  std::string complete_marker = USER_TURN_COMPLETE_MARKER;
  std::string incomplete_short_marker = USER_TURN_INCOMPLETE_SHORT_MARKER;
  std::string incomplete_long_marker = USER_TURN_INCOMPLETE_LONG_MARKER;
  /// Seconds to wait after a short or long incomplete turn before re-prompting.
  double incomplete_short_timeout = 5.0;
  double incomplete_long_timeout = 10.0;
  std::optional<std::string> incomplete_short_prompt;
  std::optional<std::string> incomplete_long_prompt;

  /// The complete, short and long markers, in that order.
  std::array<std::string, 3> markers() const {
    return {complete_marker, incomplete_short_marker, incomplete_long_marker};
  }
  std::string completion_instructions() const;
  std::string short_prompt() const;
  std::string long_prompt() const;
};

}  // namespace pipecat
