target_sources(pipecat PRIVATE
  frame_processor.cpp
)

add_subdirectory(aggregators)
add_subdirectory(audio)
add_subdirectory(filters)
add_subdirectory(frameworks)
add_subdirectory(metrics)
add_subdirectory(video)
