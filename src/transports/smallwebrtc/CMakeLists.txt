# The sources are guarded by PIPECAT_WITH_WEBRTC; without it they compile to nothing.
if(PIPECAT_WITH_WEBRTC)
  target_sources(pipecat PRIVATE
    connection.cpp
    http_server.cpp
    request_handler.cpp
    transport.cpp
  )
endif()
