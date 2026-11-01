# Resolves pipecat's third-party dependencies into the `pipecat_deps` interface target.
#
# Windows: prebuilt libraries from PIPECAT_THIRDPARTY_DIR (read-only, VC17 x64).
# Linux:   system packages (Boost >= 1.83 headers, OpenSSL).
# Gaps in both are fetched with FetchContent.

include(FetchContent)

add_library(pipecat_deps INTERFACE)

if(WIN32)
  set(PIPECAT_THIRDPARTY_DIR "C:/thirdparty"
      CACHE PATH "Root of the read-only third-party tree")
  if(NOT EXISTS "${PIPECAT_THIRDPARTY_DIR}/Boost/boost/version.hpp")
    message(FATAL_ERROR "Boost not found under PIPECAT_THIRDPARTY_DIR=${PIPECAT_THIRDPARTY_DIR}")
  endif()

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
  target_link_libraries(pipecat_deps INTERFACE Boost::headers OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  target_compile_definitions(pipecat_deps INTERFACE BOOST_ALL_NO_LIB)
endif()
