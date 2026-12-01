# Resolves pipecat's third-party dependencies into the `pipecat_deps` interface target.
#
# Boost (>= 1.83, headers) and OpenSSL come from find_package: system packages on Linux, vcpkg on
# Windows (see vcpkg.json). Windows can instead use a prebuilt tree (VC17 x64) with
# -DPIPECAT_THIRDPARTY_DIR=<root containing Boost/, OpenSSL/ and zlib/>.
# Gaps in both are fetched with FetchContent.

include(FetchContent)

add_library(pipecat_deps INTERFACE)

set(PIPECAT_THIRDPARTY_DIR "" CACHE PATH "Optional prebuilt third-party tree for Windows (Boost, OpenSSL, zlib)")

if(WIN32 AND PIPECAT_THIRDPARTY_DIR)
  if(NOT EXISTS "${PIPECAT_THIRDPARTY_DIR}/Boost/boost/version.hpp")
    message(FATAL_ERROR "Boost not found under PIPECAT_THIRDPARTY_DIR=${PIPECAT_THIRDPARTY_DIR}")
  endif()

  file(STRINGS "${PIPECAT_THIRDPARTY_DIR}/Boost/boost/version.hpp" _boost_version_line
    REGEX "^#define BOOST_VERSION [0-9]+")
  string(REGEX MATCH "[0-9]+$" PIPECAT_BOOST_VERSION "${_boost_version_line}")

  # Boost is used header-only (Asio, Beast, JSON and URL via their src.hpp).
  target_include_directories(pipecat_deps SYSTEM INTERFACE "${PIPECAT_THIRDPARTY_DIR}/Boost")
  target_compile_definitions(pipecat_deps INTERFACE BOOST_ALL_NO_LIB)

  set(_ossl "${PIPECAT_THIRDPARTY_DIR}/OpenSSL")
  add_library(pipecat_openssl_crypto STATIC IMPORTED)
  set_target_properties(pipecat_openssl_crypto PROPERTIES
    IMPORTED_LOCATION "${_ossl}/Bin/VC17/x64/libcrypto.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${_ossl}/include")
  add_library(pipecat_openssl_ssl STATIC IMPORTED)
  set_target_properties(pipecat_openssl_ssl PROPERTIES
    IMPORTED_LOCATION "${_ossl}/Bin/VC17/x64/libssl.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${_ossl}/include")
  # The prebuilt OpenSSL is built with zlib compression support.
  add_library(pipecat_zlib STATIC IMPORTED)
  set_target_properties(pipecat_zlib PROPERTIES
    IMPORTED_LOCATION "${PIPECAT_THIRDPARTY_DIR}/zlib/Bin/VC17/x64/zlib.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${PIPECAT_THIRDPARTY_DIR}/zlib/include")
  target_link_libraries(pipecat_deps INTERFACE
    pipecat_openssl_ssl pipecat_openssl_crypto pipecat_zlib ws2_32 mswsock crypt32 advapi32 user32 bcrypt)
else()
  find_package(Boost 1.83 REQUIRED)
  find_package(OpenSSL REQUIRED)
  find_package(Threads REQUIRED)
  math(EXPR PIPECAT_BOOST_VERSION
    "${Boost_VERSION_MAJOR} * 100000 + ${Boost_VERSION_MINOR} * 100 + ${Boost_VERSION_PATCH}")
  target_link_libraries(pipecat_deps INTERFACE Boost::headers OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  target_compile_definitions(pipecat_deps INTERFACE BOOST_ALL_NO_LIB)
  if(WIN32)
    target_link_libraries(pipecat_deps INTERFACE ws2_32 mswsock crypt32 advapi32 user32 bcrypt)
  endif()
endif()

# ONNX Runtime (Silero VAD). Not a system package, so Microsoft's prebuilt NuGet package is fetched: it holds
# the headers and the libraries for every platform. (Its GitHub release downloads are gone.)
option(PIPECAT_WITH_ONNXRUNTIME "Build ONNX-based analyzers (Silero VAD)" ON)
set(PIPECAT_ONNXRUNTIME_VERSION "1.20.1" CACHE STRING "ONNX Runtime release to fetch")
set(PIPECAT_ONNXRUNTIME_SHA256 "9c32108e9a1c78b090a95c2a219f244dd5f067d4caf68fb0f967103f3f20839c"
  CACHE STRING "SHA256 of that release's NuGet package; change it with the version")
if(PIPECAT_WITH_ONNXRUNTIME)
  FetchContent_Declare(onnxruntime
    URL "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${PIPECAT_ONNXRUNTIME_VERSION}/microsoft.ml.onnxruntime.${PIPECAT_ONNXRUNTIME_VERSION}.nupkg"
    URL_HASH SHA256=${PIPECAT_ONNXRUNTIME_SHA256}
    DOWNLOAD_NAME onnxruntime-${PIPECAT_ONNXRUNTIME_VERSION}.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(onnxruntime)

  # Lay the package out as include/ and lib/, which the rest of the build and the install rules expect.
  if(WIN32)
    set(_ort_rid win-x64)
  elseif(APPLE)
    if(CMAKE_OSX_ARCHITECTURES MATCHES "x86_64" OR (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"))
      set(_ort_rid osx-x64)
    else()
      set(_ort_rid osx-arm64)
    endif()
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_ort_rid linux-arm64)
  else()
    set(_ort_rid linux-x64)
  endif()
  set(_ort_native "${onnxruntime_SOURCE_DIR}/runtimes/${_ort_rid}/native")
  set(_ort_root "${CMAKE_BINARY_DIR}/_deps/onnxruntime-layout")
  file(COPY "${onnxruntime_SOURCE_DIR}/build/native/include/" DESTINATION "${_ort_root}/include")
  if(WIN32)
    file(COPY "${_ort_native}/onnxruntime.lib" "${_ort_native}/onnxruntime.dll" DESTINATION "${_ort_root}/lib")
  elseif(APPLE)
    # The dylib's install name is @rpath/libonnxruntime.1.20.1.dylib.
    configure_file("${_ort_native}/libonnxruntime.dylib"
      "${_ort_root}/lib/libonnxruntime.${PIPECAT_ONNXRUNTIME_VERSION}.dylib" COPYONLY)
    file(CREATE_LINK libonnxruntime.${PIPECAT_ONNXRUNTIME_VERSION}.dylib
      "${_ort_root}/lib/libonnxruntime.dylib" SYMBOLIC)
  else()
    # The library's soname is libonnxruntime.so.1, which the package does not name it.
    configure_file("${_ort_native}/libonnxruntime.so" "${_ort_root}/lib/libonnxruntime.so.1" COPYONLY)
    file(CREATE_LINK libonnxruntime.so.1 "${_ort_root}/lib/libonnxruntime.so" SYMBOLIC)
  endif()
  set(onnxruntime_SOURCE_DIR "${_ort_root}")
  add_library(pipecat_onnxruntime SHARED IMPORTED)
  if(WIN32)
    set_target_properties(pipecat_onnxruntime PROPERTIES
      IMPORTED_IMPLIB "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.lib"
      IMPORTED_LOCATION "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll"
      INTERFACE_INCLUDE_DIRECTORIES "${onnxruntime_SOURCE_DIR}/include")
  elseif(APPLE)
    set_target_properties(pipecat_onnxruntime PROPERTIES
      IMPORTED_LOCATION "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.dylib"
      INTERFACE_INCLUDE_DIRECTORIES "${onnxruntime_SOURCE_DIR}/include")
  else()
    set_target_properties(pipecat_onnxruntime PROPERTIES
      IMPORTED_LOCATION "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so"
      INTERFACE_INCLUDE_DIRECTORIES "${onnxruntime_SOURCE_DIR}/include")
  endif()
  target_link_libraries(pipecat_deps INTERFACE pipecat_onnxruntime)
  target_compile_definitions(pipecat_deps INTERFACE PIPECAT_WITH_ONNXRUNTIME)
endif()

# miniaudio (local audio transport): a single public-domain header, fetched.
option(PIPECAT_WITH_MINIAUDIO "Build the local audio transport" ON)
set(PIPECAT_MINIAUDIO_VERSION "0.11.22" CACHE STRING "miniaudio release to fetch")
if(PIPECAT_WITH_MINIAUDIO)
  FetchContent_Declare(miniaudio
    URL "https://raw.githubusercontent.com/mackron/miniaudio/${PIPECAT_MINIAUDIO_VERSION}/miniaudio.h"
    DOWNLOAD_NO_EXTRACT TRUE)
  FetchContent_MakeAvailable(miniaudio)
  target_include_directories(pipecat_deps SYSTEM INTERFACE "${miniaudio_SOURCE_DIR}")
  target_compile_definitions(pipecat_deps INTERFACE PIPECAT_WITH_MINIAUDIO)
  if(NOT WIN32)
    target_link_libraries(pipecat_deps INTERFACE ${CMAKE_DL_LIBS} m)
  endif()
endif()

# OpenCV (encoding and resizing raw images, cv::Mat views of frames). Off by default. Windows uses the
# prebuilt tree (<PIPECAT_THIRDPARTY_DIR>/OpenCV/Bin); elsewhere a system OpenCV 4. Only the build tree
# links it: an installed package leaves OpenCV to the consumer (pipecatConfig.cmake does not require it).
option(PIPECAT_WITH_OPENCV "Build OpenCV-backed image processing" OFF)
if(PIPECAT_WITH_OPENCV)
  if(WIN32 AND PIPECAT_THIRDPARTY_DIR)
    # The tree's OpenCVConfig.cmake needs an OpenCVModules.cmake it does not ship, so the three modules
    # are imported by hand, like OpenSSL above.
    set(_cv "${PIPECAT_THIRDPARTY_DIR}/OpenCV")
    foreach(_m core imgproc imgcodecs videoio highgui)
      if(NOT EXISTS "${_cv}/Bin/VC17/x64/Release/opencv_${_m}4110.lib")
        message(FATAL_ERROR "opencv_${_m}4110.lib not found under ${_cv}/Bin/VC17/x64/Release")
      endif()
      add_library(opencv_${_m} SHARED IMPORTED)
      set_target_properties(opencv_${_m} PROPERTIES
        IMPORTED_CONFIGURATIONS "DEBUG;RELEASE"
        IMPORTED_IMPLIB_DEBUG "${_cv}/Bin/VC17/x64/Debug/opencv_${_m}4110.lib"
        IMPORTED_LOCATION_DEBUG "${_cv}/Bin/VC17/x64/Debug/opencv_${_m}4110.dll"
        IMPORTED_IMPLIB_RELEASE "${_cv}/Bin/VC17/x64/Release/opencv_${_m}4110.lib"
        IMPORTED_LOCATION_RELEASE "${_cv}/Bin/VC17/x64/Release/opencv_${_m}4110.dll"
        MAP_IMPORTED_CONFIG_RELWITHDEBINFO RELEASE
        MAP_IMPORTED_CONFIG_MINSIZEREL RELEASE
        INTERFACE_INCLUDE_DIRECTORIES "${_cv}/include")
    endforeach()
  else()
    find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs videoio highgui)
  endif()
  # highgui is only for examples/video_capture, which links it itself.
  target_link_libraries(pipecat_deps INTERFACE opencv_core opencv_imgproc opencv_imgcodecs opencv_videoio)
  target_compile_definitions(pipecat_deps INTERFACE PIPECAT_WITH_OPENCV)
endif()

# WebRTC (SmallWebRTC transport): libdatachannel (ICE, DTLS, SRTP, SCTP, Opus RTP) and libopus, both fetched
# and built static. Off by default. Only the build tree links them: an installed package leaves them to the
# consumer, as with OpenCV. libdatachannel uses the OpenSSL found above.
option(PIPECAT_WITH_WEBRTC "Build the SmallWebRTC transport" OFF)
set(PIPECAT_LIBDATACHANNEL_VERSION "v0.24.6" CACHE STRING "libdatachannel tag to fetch")
set(PIPECAT_OPUS_VERSION "v1.5.2" CACHE STRING "libopus tag to fetch")
if(PIPECAT_WITH_WEBRTC)
  set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
  set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
  set(NO_TESTS ON CACHE BOOL "" FORCE)
  set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  # The two libraries are static whatever the global setting is, and the dependency build must not touch it.
  set(_pipecat_saved_shared "${BUILD_SHARED_LIBS}")
  set(BUILD_SHARED_LIBS OFF)
  FetchContent_Declare(libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG ${PIPECAT_LIBDATACHANNEL_VERSION} GIT_SHALLOW TRUE GIT_SUBMODULES_RECURSE TRUE)
  FetchContent_Declare(opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG ${PIPECAT_OPUS_VERSION} GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(libdatachannel opus)
  set(BUILD_SHARED_LIBS "${_pipecat_saved_shared}")
  # Built because pipecat links them, but kept out of `install`: the package leaves them to the consumer.
  set_property(DIRECTORY "${libdatachannel_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
  set_property(DIRECTORY "${opus_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
  # The static libraries end up in a shared pipecat, so they must be position independent.
  foreach(_t datachannel-static juice-static usrsctp srtp2 opus)
    if(TARGET ${_t})
      set_target_properties(${_t} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()
  endforeach()
  target_link_libraries(pipecat_deps INTERFACE LibDataChannel::LibDataChannelStatic opus)
  target_compile_definitions(pipecat_deps INTERFACE PIPECAT_WITH_WEBRTC)
endif()

include(PipecatGgml)

# Copies runtime DLLs next to an executable (Windows has no rpath).
function(pipecat_copy_runtime_dlls target)
  if(NOT WIN32)
    return()
  endif()
  if(PIPECAT_WITH_ONNXRUNTIME)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll" $<TARGET_FILE_DIR:${target}>)
  endif()
  if(PIPECAT_WITH_OPENCV)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:opencv_core> $<TARGET_FILE:opencv_imgproc> $<TARGET_FILE:opencv_imgcodecs> $<TARGET_FILE:opencv_videoio> $<TARGET_FILE:opencv_highgui>
        $<TARGET_FILE_DIR:${target}>)
  endif()
  if(PIPECAT_BUILD_SHARED)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:pipecat> $<TARGET_FILE_DIR:${target}>)
  endif()
endfunction()
