#include "pipecat/utils/data.hpp"

#include <cstdlib>
#include <filesystem>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {
namespace fs = std::filesystem;

// Directory of the shared library holding this code, or of the executable for a static build.
fs::path module_dir() {
#ifdef _WIN32
  HMODULE module = nullptr;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCSTR>(&module_dir), &module))
    return {};
  wchar_t buf[MAX_PATH * 4];
  DWORD n = GetModuleFileNameW(module, buf, static_cast<DWORD>(std::size(buf)));
  if (n == 0 || n == std::size(buf)) return {};
  return fs::path(std::wstring(buf, n)).parent_path();
#else
  Dl_info info;
  if (!dladdr(reinterpret_cast<void*>(&module_dir), &info) || !info.dli_fname) return {};
  return fs::path(info.dli_fname).parent_path();
#endif
}
}  // namespace

std::string data_file(std::string_view name) {
  std::vector<fs::path> candidates;
  if (const char* env = std::getenv("PIPECAT_DATA_DIR")) candidates.push_back(fs::path(env) / name);
  if (fs::path dir = module_dir(); !dir.empty()) {
    candidates.push_back((dir / ".." / "share" / "pipecat" / name).lexically_normal());
    candidates.push_back(dir / "data" / name);
  }
#ifdef PIPECAT_EMBED_SOURCE_DATA_DIR
  candidates.push_back(fs::path(PIPECAT_EMBED_SOURCE_DATA_DIR) / name);
#endif
  candidates.push_back(fs::path("data") / name);
  for (const auto& c : candidates) {
    std::error_code ec;
    if (fs::exists(c, ec)) return c.string();
  }
  return candidates.front().string();
}

}  // namespace pipecat
