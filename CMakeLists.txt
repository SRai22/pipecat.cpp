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
# Falls back to the source tree's data/ when no installed copy is found, so build-tree binaries find the
# models. Turn OFF when packaging so no build path ends up in the binary.
option(PIPECAT_EMBED_SOURCE_DATA_DIR "Embed the source data/ path as a last-resort model location" ON)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(PipecatDependencies)

if(PIPECAT_BUILD_SHARED)
  add_library(pipecat SHARED)
  # shortcut: exports every symbol instead of annotating ~400 classes, when a shared build needs a stable
  # surface, add a PIPECAT_API export macro (generate_export_header) and drop this.
  set_target_properties(pipecat PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
else()
  add_library(pipecat STATIC)
endif()
add_library(pipecat::pipecat ALIAS pipecat)
set_target_properties(pipecat PROPERTIES EXPORT_NAME pipecat)

# What a consumer needs, resolved by pipecatConfig.cmake (find_dependency) after install; pipecat_deps
# serves the build tree.
set(_pipecat_install_deps Threads::Threads)
if(WIN32)
  list(APPEND _pipecat_install_deps ws2_32 mswsock crypt32 advapi32 user32 bcrypt)
endif()
list(APPEND _pipecat_install_deps Boost::headers OpenSSL::SSL OpenSSL::Crypto)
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
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
endfunction()

# Boost.JSON is compiled once (utils/boost_src.cpp). A static pipecat holds it itself. A shared pipecat
# keeps it in a static library that the DLL and every consumer link, each with its own copy: its static data
# (object::empty_, default_resource::instance_) cannot be imported from a DLL. Boost.JSON frees through the
# shared CRT and tests capacity, not addresses, so objects may cross the boundary.
if(PIPECAT_BUILD_SHARED)
  add_library(pipecat_boost_json STATIC src/utils/boost_src.cpp)
  set_target_properties(pipecat_boost_json PROPERTIES POSITION_INDEPENDENT_CODE ON)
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

if(PIPECAT_EMBED_SOURCE_DATA_DIR)
  target_compile_definitions(pipecat PRIVATE
    PIPECAT_EMBED_SOURCE_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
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
install(DIRECTORY data/ DESTINATION ${CMAKE_INSTALL_DATADIR}/pipecat)
if(PIPECAT_WITH_ONNXRUNTIME)
  # Consumers link ONNX Runtime through pipecat; ship the copy pipecat was built against.
  if(WIN32)
    install(FILES "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.lib" DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(FILES "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll" DESTINATION ${CMAKE_INSTALL_BINDIR})
  else()
    file(GLOB _ort_libs "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so*")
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
