target_sources(pipecat PRIVATE
  asyncio.cpp
  base_object.cpp
  data.cpp
  errors.cpp
  logger.cpp
  network.cpp
  string.cpp
)

add_subdirectory(context)
