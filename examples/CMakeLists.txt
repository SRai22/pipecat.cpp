# Examples are listed explicitly; each is a folder with a main.cpp.
foreach(name
    hello_pipeline
    live_checks
    local_voice_bot
    websocket_voice_bot
  )
  add_executable(example_${name} ${CMAKE_CURRENT_SOURCE_DIR}/${name}/main.cpp)
  target_link_libraries(example_${name} PRIVATE pipecat::pipecat)
  pipecat_copy_runtime_dlls(example_${name})
endforeach()

# Uses the mock servers and the loopback transport.
target_link_libraries(example_live_checks PRIVATE pipecat_testing)

# Needs OpenCV's HighGUI for the window.
if(PIPECAT_WITH_OPENCV)
  add_executable(example_video_capture ${CMAKE_CURRENT_SOURCE_DIR}/video_capture/main.cpp)
  target_link_libraries(example_video_capture PRIVATE pipecat::pipecat opencv_highgui)
  pipecat_copy_runtime_dlls(example_video_capture)

  # Times the per-frame steps of a vision bot; needs no camera.
  add_executable(example_vision_bench ${CMAKE_CURRENT_SOURCE_DIR}/vision_bench/main.cpp)
  target_link_libraries(example_vision_bench PRIVATE pipecat::pipecat)
  pipecat_copy_runtime_dlls(example_vision_bench)
endif()

# Needs the WebRTC stack (libdatachannel and Opus).
if(PIPECAT_WITH_WEBRTC)
  add_executable(example_smallwebrtc_voice_bot ${CMAKE_CURRENT_SOURCE_DIR}/smallwebrtc_voice_bot/main.cpp)
  target_link_libraries(example_smallwebrtc_voice_bot PRIVATE pipecat::pipecat)
  pipecat_copy_runtime_dlls(example_smallwebrtc_voice_bot)

  add_executable(example_ovms_voice_bot ${CMAKE_CURRENT_SOURCE_DIR}/ovms_voice_bot/main.cpp)
  target_link_libraries(example_ovms_voice_bot PRIVATE pipecat::pipecat)
  pipecat_copy_runtime_dlls(example_ovms_voice_bot)

  # Haru-4B through its websocket sidecar.
  add_executable(example_haru_voice_bot ${CMAKE_CURRENT_SOURCE_DIR}/haru_voice_bot/main.cpp)
  target_link_libraries(example_haru_voice_bot PRIVATE pipecat::pipecat)
  pipecat_copy_runtime_dlls(example_haru_voice_bot)

  # whisper.cpp and llama.cpp in-process.
  if(PIPECAT_WITH_LLAMA AND PIPECAT_WITH_WHISPER)
    add_executable(example_llamacpp_voice_bot ${CMAKE_CURRENT_SOURCE_DIR}/llamacpp_voice_bot/main.cpp)
    target_link_libraries(example_llamacpp_voice_bot PRIVATE pipecat::pipecat)
    pipecat_copy_runtime_dlls(example_llamacpp_voice_bot)
  endif()

  # A camera (OpenCV), whisper.cpp in-process and a vision model on llama-server.
  if(PIPECAT_WITH_OPENCV AND PIPECAT_WITH_WHISPER)
    add_executable(example_vision_voice_bot ${CMAKE_CURRENT_SOURCE_DIR}/vision_voice_bot/main.cpp)
    target_link_libraries(example_vision_voice_bot PRIVATE pipecat::pipecat)
    pipecat_copy_runtime_dlls(example_vision_voice_bot)
  endif()
endif()
