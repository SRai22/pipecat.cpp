// The instruction that teaches an LLM to write expression tags.
#pragma once

#include <optional>
#include <string>

#include "pipecat/expressive/expression.hpp"
#include "pipecat/expressive/policy.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Builds the instruction for an LLM in an expressive conversation: the tags the TTS service
/// can perform, by their universal names, and the developer's guidance on how to answer.
/// Returns nullopt when the service can perform none of the tags offered.
std::optional<std::string> expression_instructions(const std::optional<ExpressionCapabilities>& capabilities,
                                                   const ExpressionPolicy& policy = {});

/// Tells what the policy asks for that the service can't perform, or nullopt when it can perform it all.
std::optional<std::string> expression_policy_warning(const std::optional<ExpressionCapabilities>& capabilities,
                                                     const ExpressionPolicy& policy);

}  // namespace pipecat
