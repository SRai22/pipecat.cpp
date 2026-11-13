target_sources(pipecat PRIVATE
  asyncio.cpp
  base_object.cpp
  data.cpp
  errors.cpp
  image.cpp
  logger.cpp
  network.cpp
  string.cpp
  video_in_sampler.cpp
)

add_subdirectory(context)
