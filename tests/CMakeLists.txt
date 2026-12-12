# Test sources are listed explicitly; a new test file must be added here.
add_executable(pipecat_tests
  main.cpp
  test_async_tools.cpp
  test_backchannel.cpp
  test_asyncio.cpp
  test_audio_buffer.cpp
  test_behavior_checks.cpp
  test_cross_module.cpp
  test_elevenlabs_http_stt.cpp
  test_elevenlabs_tts.cpp
  test_expressive.cpp
  test_image.cpp
  test_llm.cpp
  test_llm_extension.cpp
  test_llm_tool_extensions.cpp
  test_text_aggregators.cpp
  test_strip_markdown.cpp
  test_redaction.cpp
  test_observers.cpp
  test_files.cpp
  test_file_resolver.cpp
  test_ttfat.cpp
  test_tts_audio_base.cpp
  test_perception.cpp
  test_live_openai_extensions.cpp
  test_live_elevenlabs_words.cpp
  test_turn_classifier.cpp
  test_wake_phrase.cpp
  test_turn_completion.cpp
  test_logger.cpp
  test_loopback_transport.cpp
  test_multipart.cpp
  test_network.cpp
  test_openai_stt.cpp
  test_openai_tts.cpp
  test_pipeline.cpp
  test_rtvi.cpp
  test_segmented_stt.cpp
  test_service_switcher.cpp
  test_service_usability.cpp
  test_services.cpp
  test_structured_inference.cpp
  test_summarization.cpp
  test_transports.cpp
  test_tts.cpp
  test_turn_config.cpp
  test_turns.cpp
  test_video.cpp
  test_vision_rules.cpp
  test_vad_processor.cpp
  test_websocket_connection.cpp
  test_websocket_services.cpp
)
target_link_libraries(pipecat_tests PRIVATE pipecat::pipecat pipecat_testing)
# Need model files at run time, so they are skipped without them (see the file).
if(PIPECAT_WITH_LLAMA)
  target_sources(pipecat_tests PRIVATE test_llamacpp_llm.cpp)
endif()
if(PIPECAT_WITH_WHISPER)
  target_sources(pipecat_tests PRIVATE test_whispercpp_stt.cpp)
endif()

if(PIPECAT_WITH_WEBRTC)
  target_sources(pipecat_tests PRIVATE test_smallwebrtc.cpp)
endif()
pipecat_copy_runtime_dlls(pipecat_tests)
target_precompile_headers(pipecat_tests PRIVATE ${PROJECT_SOURCE_DIR}/include/pipecat/frames/frames.hpp)

# A separate shared module with hidden visibility, the setting under which duplicated type_info breaks
# dynamic_cast. Built into the tests' output folder so Windows finds the DLL.
add_library(pipecat_cross_module SHARED cross_module/cross_module.cpp)
target_compile_definitions(pipecat_cross_module PRIVATE PIPECAT_CROSS_MODULE_BUILD)
target_link_libraries(pipecat_cross_module PRIVATE pipecat::pipecat)
set_target_properties(pipecat_cross_module PROPERTIES
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
target_include_directories(pipecat_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pipecat_tests PRIVATE pipecat_cross_module)

# Link the compiled Boost.Test library when there is one (system Boost); otherwise (the Windows
# third-party tree ships headers only) compile the header-only runner into main.cpp.
if(NOT WIN32)
  find_package(Boost 1.83 QUIET COMPONENTS unit_test_framework)
endif()
if(TARGET Boost::unit_test_framework)
  target_link_libraries(pipecat_tests PRIVATE Boost::unit_test_framework)
  get_target_property(_boost_test_type Boost::unit_test_framework TYPE)
  if(_boost_test_type STREQUAL "SHARED_LIBRARY")
    target_compile_definitions(pipecat_tests PRIVATE BOOST_TEST_DYN_LINK)
  endif()
else()
  target_compile_definitions(pipecat_tests PRIVATE PIPECAT_BOOST_TEST_INCLUDED)
endif()

# One ctest entry per test case.
include(PipecatDiscoverTests)
pipecat_discover_boost_tests(pipecat_tests)
