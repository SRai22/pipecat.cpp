target_sources(pipecat PRIVATE
  utils.cpp
)

add_subdirectory(resamplers)
add_subdirectory(turn)
add_subdirectory(vad)
