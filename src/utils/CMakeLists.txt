target_sources(pipecat PRIVATE
  asyncio.cpp
  base_object.cpp
  data.cpp
  errors.cpp
  file_resolver.cpp
  image.cpp
  logger.cpp
  network.cpp
  security/redaction.cpp
  string.cpp
  text/pattern_pair_aggregator.cpp
  text/simple_text_aggregator.cpp
  text/skip_tags_aggregator.cpp
  text/strip_markdown.cpp
  video_in_sampler.cpp
)

add_subdirectory(context)
