cmake_minimum_required(VERSION 3.24)

project(pipecat_cpp VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PIPECAT_BUILD_TESTS "Build the unit tests" ON)
option(PIPECAT_BUILD_EXAMPLES "Build the examples" ON)
# ON builds a shared library (pipecat.dll on Windows). Not usable on Windows yet: exporting every symbol
# exceeds the linker's 65535-export limit, so the public API needs explicit export annotations first.
option(PIPECAT_BUILD_SHARED "Build pipecat as a shared library" OFF)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(PipecatDependencies)

if(PIPECAT_BUILD_SHARED)
  add_library(pipecat SHARED)
  # MSVC exports nothing by default; export every symbol instead of annotating the headers.
  set_target_properties(pipecat PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
else()
  add_library(pipecat STATIC)
endif()
add_library(pipecat::pipecat ALIAS pipecat)
add_subdirectory(src)
target_include_directories(pipecat PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(pipecat PUBLIC pipecat_deps)
# Default location of bundled model data (e.g. silero_vad.onnx).
target_compile_definitions(pipecat PRIVATE PIPECAT_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")

if(MSVC)
  target_compile_options(pipecat PUBLIC /bigobj /utf-8 /W3 /permissive- /Zc:__cplusplus)
  # The prebuilt third-party libraries ship without their PDBs.
  target_link_options(pipecat INTERFACE /ignore:4099)
  target_compile_definitions(pipecat PUBLIC _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(pipecat PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

if(PIPECAT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(PIPECAT_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

install(TARGETS pipecat ARCHIVE DESTINATION lib LIBRARY DESTINATION lib RUNTIME DESTINATION bin)
install(DIRECTORY include/ DESTINATION include)
install(DIRECTORY data/ DESTINATION share/pipecat)
