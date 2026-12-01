cmake_minimum_required(VERSION 3.24)

project(pipecat_cpp VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(PIPECAT_BUILD_TESTS "Build the unit tests" ON)
option(PIPECAT_BUILD_EXAMPLES "Build the examples" ON)
# Static by default. There is no ABI promise before 1.0: a shared build must be consumed with the same
# compiler, standard library and Boost version it was built with.
option(PIPECAT_BUILD_SHARED "Build pipecat as a shared library" OFF)
# Falls back to the build's downloaded models when no installed copy is found, so build-tree binaries find
# them. Turn OFF when packaging so no build path ends up in the binary.
option(PIPECAT_EMBED_SOURCE_DATA_DIR "Embed the downloaded models path as a last-resort model location" ON)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(PipecatDependencies)
if(PIPECAT_WITH_ONNXRUNTIME)
  include(PipecatModels)
endif()

math(EXPR _boost_major "${PIPECAT_BOOST_VERSION} / 100000")
math(EXPR _boost_minor "${PIPECAT_BOOST_VERSION} / 100 % 1000")
math(EXPR _boost_patch "${PIPECAT_BOOST_VERSION} % 100")
set(PIPECAT_BOOST_VERSION_DOTTED "${_boost_major}.${_boost_minor}.${_boost_patch}")
# No ABI promise before 1.0: every minor version, and every Boost version, gets its own symbols.
set(PIPECAT_ABI_NAMESPACE
  "v${PROJECT_VERSION_MAJOR}_${PROJECT_VERSION_MINOR}_boost${PIPECAT_BOOST_VERSION}")
set(PIPECAT_GENERATED_INCLUDE_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated/include)
configure_file(cmake/version.hpp.in ${PIPECAT_GENERATED_INCLUDE_DIR}/pipecat/version.hpp @ONLY)

if(PIPECAT_BUILD_SHARED)
  add_library(pipecat SHARED)
  # Exports every function. Data needs PIPECAT_API (dllimport on the consumer side). A curated binary
  # interface is the C facade's job, not this build's.
  set_target_properties(pipecat PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
else()
  add_library(pipecat STATIC)
  target_compile_definitions(pipecat PUBLIC PIPECAT_STATIC_DEFINE)
endif()
add_library(pipecat::pipecat ALIAS pipecat)
include(GenerateExportHeader)
generate_export_header(pipecat EXPORT_MACRO_NAME PIPECAT_API
  EXPORT_FILE_NAME ${PIPECAT_GENERATED_INCLUDE_DIR}/pipecat/export.hpp)
# PIC so the static library can be linked into a consumer's shared object; the postfix lets Debug and
# Release (different MSVC runtimes) install side by side.
set_target_properties(pipecat PROPERTIES EXPORT_NAME pipecat POSITION_INDEPENDENT_CODE ON DEBUG_POSTFIX d)
# An installed shared library finds the ONNX Runtime copy installed beside it.
if(PIPECAT_BUILD_SHARED)
  set_target_properties(pipecat PROPERTIES INSTALL_RPATH "$<IF:$<PLATFORM_ID:Darwin>,@loader_path,$ORIGIN>")
endif()

# What a consumer needs, resolved by pipecatConfig.cmake (find_dependency) after install; pipecat_deps
# serves the build tree.
set(_pipecat_install_deps Threads::Threads)
if(WIN32)
  list(APPEND _pipecat_install_deps ws2_32 mswsock crypt32 advapi32 user32 bcrypt)
endif()
if(WIN32 AND PIPECAT_THIRDPARTY_DIR)
  # pipecatConfig.cmake defines these from the copies installed below and the Boost tree.
  set(PIPECAT_PREBUILT_DEPS ON)
  list(APPEND _pipecat_install_deps
    pipecat_thirdparty_boost pipecat_openssl_ssl pipecat_openssl_crypto pipecat_zlib)
else()
  set(PIPECAT_PREBUILT_DEPS OFF)
  list(APPEND _pipecat_install_deps Boost::headers OpenSSL::SSL OpenSSL::Crypto)
endif()
set(_pipecat_install_defs BOOST_ALL_NO_LIB)
if(PIPECAT_WITH_ONNXRUNTIME)
  list(APPEND _pipecat_install_deps pipecat_onnxruntime)
  list(APPEND _pipecat_install_defs PIPECAT_WITH_ONNXRUNTIME)
endif()
if(PIPECAT_WITH_MINIAUDIO)
  list(APPEND _pipecat_install_defs PIPECAT_WITH_MINIAUDIO)
  if(NOT WIN32)
    list(APPEND _pipecat_install_deps ${CMAKE_DL_LIBS} m)
  endif()
endif()

function(pipecat_link_deps target)
  target_link_libraries(${target} PUBLIC
    $<BUILD_INTERFACE:pipecat_deps> "$<INSTALL_INTERFACE:${_pipecat_install_deps}>")
  target_compile_definitions(${target} PUBLIC "$<INSTALL_INTERFACE:${_pipecat_install_defs}>")
  target_include_directories(${target} PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${PIPECAT_GENERATED_INCLUDE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
endfunction()

# Boost.JSON is compiled once (utils/boost_src.cpp). A static pipecat holds it itself. A shared pipecat
# keeps it in a static library that the DLL and every consumer link, each with its own copy: its static data
# (object::empty_, default_resource::instance_) cannot be imported from a DLL. Boost.JSON frees through the
# shared CRT and tests capacity, not addresses, so objects may cross the boundary.
if(PIPECAT_BUILD_SHARED)
  add_library(pipecat_boost_json STATIC src/utils/boost_src.cpp)
  set_target_properties(pipecat_boost_json PROPERTIES POSITION_INDEPENDENT_CODE ON DEBUG_POSTFIX d)
  pipecat_link_deps(pipecat_boost_json)
  target_link_libraries(pipecat PUBLIC pipecat_boost_json)
else()
  target_sources(pipecat PRIVATE src/utils/boost_src.cpp)
endif()
set_source_files_properties(src/utils/boost_src.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

pipecat_link_deps(pipecat)
add_subdirectory(src)

# frames.hpp and asyncio.hpp are included by nearly every translation unit.
target_precompile_headers(pipecat PRIVATE
  include/pipecat/frames/frames.hpp include/pipecat/utils/asyncio.hpp)

if(PIPECAT_EMBED_SOURCE_DATA_DIR AND PIPECAT_WITH_ONNXRUNTIME)
  target_compile_definitions(pipecat PRIVATE
    PIPECAT_EMBED_SOURCE_DATA_DIR="${PIPECAT_MODELS_DIR}")
endif()

if(MSVC)
  target_compile_options(pipecat PUBLIC /bigobj /utf-8 /W3 /permissive- /Zc:__cplusplus)
  if(PIPECAT_BUILD_SHARED)
    target_compile_options(pipecat_boost_json PRIVATE /bigobj /utf-8 /W3 /permissive- /Zc:__cplusplus)
  endif()
  # The prebuilt third-party libraries ship without their PDBs.
  target_link_options(pipecat INTERFACE /ignore:4099)
  target_compile_definitions(pipecat PUBLIC _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  if(PIPECAT_BUILD_SHARED)
    target_compile_definitions(pipecat_boost_json PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  endif()
else()
  target_compile_options(pipecat PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

if(PIPECAT_BUILD_TESTS OR PIPECAT_BUILD_EXAMPLES)
  add_subdirectory(tests/support)
endif()

if(PIPECAT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(PIPECAT_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# Install: `find_package(pipecat CONFIG REQUIRED)` then link `pipecat::pipecat`.
set(_pipecat_targets pipecat)
if(PIPECAT_BUILD_SHARED)
  list(APPEND _pipecat_targets pipecat_boost_json)
endif()
install(TARGETS ${_pipecat_targets} EXPORT pipecatTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${PIPECAT_GENERATED_INCLUDE_DIR}/pipecat/version.hpp ${PIPECAT_GENERATED_INCLUDE_DIR}/pipecat/export.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pipecat)
if(PIPECAT_WITH_ONNXRUNTIME)
  get_property(_pipecat_models GLOBAL PROPERTY PIPECAT_MODEL_FILES)
  # data/README.md carries the models' attribution.
  install(FILES ${_pipecat_models} data/README.md DESTINATION ${CMAKE_INSTALL_DATADIR}/pipecat)
endif()
if(PIPECAT_PREBUILT_DEPS)
  # Pasted into pipecatConfig.cmake as a quoted literal, where backslashes would be escapes.
  file(TO_CMAKE_PATH "${PIPECAT_THIRDPARTY_DIR}" PIPECAT_THIRDPARTY_DIR_NORMALIZED)
  # The exact OpenSSL and zlib pipecat was linked with; the static libraries go into every consumer.
  foreach(_dep pipecat_openssl_ssl pipecat_openssl_crypto pipecat_zlib)
    get_target_property(_dep_file ${_dep} IMPORTED_LOCATION)
    get_filename_component(_dep_name "${_dep_file}" NAME)
    set(PIPECAT_${_dep}_NAME ${_dep_name})
    install(FILES "${_dep_file}" DESTINATION ${CMAKE_INSTALL_LIBDIR}/pipecat_thirdparty)
  endforeach()
  install(DIRECTORY "${PIPECAT_THIRDPARTY_DIR}/OpenSSL/include/" DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pipecat_thirdparty)
else()
  string(REGEX MATCH "^[0-9]+\\.[0-9]+" PIPECAT_OPENSSL_MAJOR_MINOR "${OPENSSL_VERSION}")
  string(REGEX MATCH "^[0-9]+" _ossl_major "${OPENSSL_VERSION}")
  math(EXPR PIPECAT_OPENSSL_NEXT_MAJOR "${_ossl_major} + 1")
endif()
if(PIPECAT_WITH_ONNXRUNTIME)
  # Consumers link ONNX Runtime through pipecat; ship the copy pipecat was built against.
  if(WIN32)
    install(FILES "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.lib" DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(FILES "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll" DESTINATION ${CMAKE_INSTALL_BINDIR})
  else()
    file(GLOB _ort_libs "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so*" "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime*.dylib")
    install(FILES ${_ort_libs} DESTINATION ${CMAKE_INSTALL_LIBDIR})
  endif()
  install(DIRECTORY "${onnxruntime_SOURCE_DIR}/include/" DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pipecat_onnxruntime)
endif()

set(PIPECAT_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/pipecat)
install(EXPORT pipecatTargets NAMESPACE pipecat:: DESTINATION ${PIPECAT_CMAKE_DIR})
configure_package_config_file(cmake/pipecatConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/pipecatConfig.cmake
  INSTALL_DESTINATION ${PIPECAT_CMAKE_DIR})
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/pipecatConfigVersion.cmake
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/pipecatConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/pipecatConfigVersion.cmake
  DESTINATION ${PIPECAT_CMAKE_DIR})
