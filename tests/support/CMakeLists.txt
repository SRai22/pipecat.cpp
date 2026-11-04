# Test helpers (mock servers, loopback transport, run_test). Not part of the installed library.
add_library(pipecat_testing STATIC
  loopback_transport.cpp
  mock_http_server.cpp
  mock_websocket_server.cpp
  utils.cpp
)
target_include_directories(pipecat_testing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pipecat_testing PUBLIC pipecat::pipecat)
