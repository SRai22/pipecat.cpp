// The instruction that teaches an LLM to write expression tags.
#pragma once

#include <optional>
#include <string>

#include "pipecat/expressive/expression.hpp"
#include "pipecat/expressive/perception.hpp"
#include "pipecat/expressive/policy.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Builds the instruction for an LLM in an expressive conversation: the tags the TTS service
/// can perform, by their universal names, and the developer's guidance on how to answer.
/// With `perception`, also how to read the readings of how the user spoke that start their messages.
/// Returns nullopt when nothing is perceived and the service can perform none of the tags offered.
std::optional<std::string> expression_instructions(const std::optional<ExpressionCapabilities>& capabilities,
                                                   const ExpressionPolicy& policy = {},
                                                   const std::optional<PerceptionCapabilities>& perception = std::nullopt);

/// Tells what the policy asks for that the service can't perform, or nullopt when it can perform it all.
std::optional<std::string> expression_policy_warning(const std::optional<ExpressionCapabilities>& capabilities,
                                                     const ExpressionPolicy& policy);

}  // namespace pipecat
