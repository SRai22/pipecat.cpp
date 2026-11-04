target_sources(pipecat PRIVATE
  base_input.cpp
  base_output.cpp
)

add_subdirectory(local)
add_subdirectory(websocket)
