// Perception: how the user said what they said (expressive conversation, alpha).
#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// One reading of how the user spoke: either the likeliest labels with how sure the reading is of each
/// (0 to 1, likeliest first), or a measure such as words per second.
struct PerceptionSignal {
  std::string name;
  std::vector<std::pair<std::string, double>> labels;
  std::optional<double> value;
};

/// One signal a perception producer reports: its name, a short line on how to read it, and the labels it
/// can report (empty for a signal read as a value).
struct PerceptionTerm {
  std::string name;
  std::string description;
  std::vector<std::string> labels;
};

/// The signals a perception producer reports.
struct PerceptionCapabilities {
  std::vector<PerceptionTerm> signals;
  /// These signals and `other`'s. A signal both report keeps every label either can report and the first
  /// description that is not empty.
  PerceptionCapabilities merge(const PerceptionCapabilities& other) const;
};

/// A reading as written at the head of the user's message to the LLM:
/// `([tone frustrated=0.86, neutral=0.10],[speech_rate value=4.1])`.
std::string format_perception(const std::vector<PerceptionSignal>& signals);

/// Merges a reading into the readings of the same turn so far, keeping the higher of each: a value keeps its
/// highest, labels keep every label either reading has with its highest confidence, likeliest first.
/// Signals stay in the order they were first read.
std::vector<PerceptionSignal> merge_perception(const std::optional<std::vector<PerceptionSignal>>& merged,
                                               const std::vector<PerceptionSignal>& reading);

}  // namespace pipecat
