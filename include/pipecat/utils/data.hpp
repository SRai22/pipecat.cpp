// Locates the model files shipped with pipecat.
#pragma once

#include <string>
#include <string_view>

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Path of a bundled data file such as "silero_vad.onnx". Looks, in order, in `$PIPECAT_DATA_DIR`,
/// `<directory of the running module>/../share/pipecat` (an installed prefix), `<module directory>/data`,
/// and the build's downloaded models when the build embedded it (`PIPECAT_EMBED_SOURCE_DATA_DIR`). Returns
/// the first existing file, or the first candidate if none exists.
std::string data_file(std::string_view name);

}  // namespace pipecat
