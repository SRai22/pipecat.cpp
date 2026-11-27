# In-process llama.cpp (LLM) and whisper.cpp (speech-to-text). Both off by default, fetched and built static.
# Only the build tree links them: an installed package leaves them to the consumer, as with WebRTC.
#
# Both projects build the ggml tensor library, and one binary can hold only one. llama.cpp is added first
# and defines the `ggml` target; whisper.cpp then uses it instead of its own copy. Change the two versions
# together, and rebuild and run both with a model when you do.
#
# To build from a source tree already on disk: -DFETCHCONTENT_SOURCE_DIR_LLAMA_CPP=<dir> (or _WHISPER_CPP).

option(PIPECAT_WITH_LLAMA "Build the in-process llama.cpp LLM service" OFF)
option(PIPECAT_WITH_WHISPER "Build the in-process whisper.cpp STT service" OFF)
set(PIPECAT_LLAMA_CPP_VERSION "v1.1.0" CACHE STRING "llama.cpp tag to fetch")
set(PIPECAT_LLAMA_CPP_SHA256 "370603b8d973f4c02cd68ff2b815859c0f71878a57075cf2758015ceb7fc7990"
  CACHE STRING "SHA256 of that tag's source archive; change it with the version")
set(PIPECAT_WHISPER_CPP_VERSION "v1.9.6" CACHE STRING "whisper.cpp tag to fetch")
set(PIPECAT_WHISPER_CPP_SHA256 "7ab15dc88022d2425ad94dcffd8abbf1b6d7018089b4e48d6b40780738e0b445"
  CACHE STRING "SHA256 of that tag's source archive; change it with the version")

if(NOT PIPECAT_WITH_LLAMA AND NOT PIPECAT_WITH_WHISPER)
  return()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  message(WARNING "ggml is unoptimized in a Debug build and models run many times slower; use Release.")
endif()

# Static and position independent whatever the global settings are, which are restored afterwards.
set(_pipecat_saved_shared "${BUILD_SHARED_LIBS}")
set(_pipecat_saved_pic "${CMAKE_POSITION_INDEPENDENT_CODE}")
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)  # whisper.cpp's option() would otherwise drop the setting above
set(_pipecat_ggml_projects)

if(PIPECAT_WITH_LLAMA)
  set(LLAMA_BUILD_COMMON ON CACHE BOOL "" FORCE)  # chat templates, tool-call parsing, samplers
  foreach(_o TESTS TOOLS EXAMPLES SERVER APP UI)
    set(LLAMA_BUILD_${_o} OFF CACHE BOOL "" FORCE)
  endforeach()
  set(LLAMA_USE_PREBUILT_UI OFF CACHE BOOL "" FORCE)  # otherwise the build downloads a web page
  set(LLAMA_OPENSSL OFF CACHE BOOL "" FORCE)          # pipecat does not download models through llama.cpp
  FetchContent_Declare(llama_cpp
    URL "https://github.com/ggml-org/llama.cpp/archive/refs/tags/${PIPECAT_LLAMA_CPP_VERSION}.tar.gz"
    URL_HASH SHA256=${PIPECAT_LLAMA_CPP_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  list(APPEND _pipecat_ggml_projects llama_cpp)
  target_link_libraries(pipecat_deps INTERFACE llama-common llama)
  target_compile_definitions(pipecat_deps INTERFACE PIPECAT_WITH_LLAMA)
endif()

if(PIPECAT_WITH_WHISPER)
  foreach(_o TESTS EXAMPLES SERVER)
    set(WHISPER_BUILD_${_o} OFF CACHE BOOL "" FORCE)
  endforeach()
  FetchContent_Declare(whisper_cpp
    URL "https://github.com/ggml-org/whisper.cpp/archive/refs/tags/${PIPECAT_WHISPER_CPP_VERSION}.tar.gz"
    URL_HASH SHA256=${PIPECAT_WHISPER_CPP_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  list(APPEND _pipecat_ggml_projects whisper_cpp)
  target_link_libraries(pipecat_deps INTERFACE whisper)
  target_compile_definitions(pipecat_deps INTERFACE PIPECAT_WITH_WHISPER)
endif()

# In list order, so llama.cpp's ggml comes first.
foreach(_p IN LISTS _pipecat_ggml_projects)
  FetchContent_MakeAvailable(${_p})
  set_property(DIRECTORY "${${_p}_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
endforeach()

set(BUILD_SHARED_LIBS "${_pipecat_saved_shared}")
unset(CMAKE_POLICY_DEFAULT_CMP0077)
set(CMAKE_POSITION_INDEPENDENT_CODE "${_pipecat_saved_pic}")
