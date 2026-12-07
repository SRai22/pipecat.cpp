target_sources(pipecat PRIVATE
  ai_service.cpp
  async_tool_llm_extension.cpp
  llm_service.cpp
  segmented_stt_service.cpp
  stt_service.cpp
  tts_service.cpp
  websocket_service.cpp
)

add_subdirectory(anthropic)
add_subdirectory(cartesia)
add_subdirectory(deepgram)
add_subdirectory(elevenlabs)
add_subdirectory(google)
add_subdirectory(haru)
add_subdirectory(openai)
if(PIPECAT_WITH_LLAMA)
  add_subdirectory(llamacpp)
endif()
if(PIPECAT_WITH_WHISPER)
  add_subdirectory(whispercpp)
endif()
