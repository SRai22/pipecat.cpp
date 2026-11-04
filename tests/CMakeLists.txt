# Test sources are listed explicitly; a new test file must be added here.
add_executable(pipecat_tests
  main.cpp
  test_asyncio.cpp
  test_audio_buffer.cpp
  test_behavior_checks.cpp
  test_elevenlabs_http_stt.cpp
  test_elevenlabs_tts.cpp
  test_expressive.cpp
  test_llm.cpp
  test_loopback_transport.cpp
  test_multipart.cpp
  test_network.cpp
  test_pipeline.cpp
  test_rtvi.cpp
  test_segmented_stt.cpp
  test_service_switcher.cpp
  test_services.cpp
  test_structured_inference.cpp
  test_summarization.cpp
  test_transports.cpp
  test_tts.cpp
  test_turn_config.cpp
  test_turns.cpp
  test_vad_processor.cpp
)
target_link_libraries(pipecat_tests PRIVATE pipecat::pipecat)
pipecat_copy_runtime_dlls(pipecat_tests)
add_test(NAME pipecat_tests COMMAND pipecat_tests)
target_precompile_headers(pipecat_tests PRIVATE ${PROJECT_SOURCE_DIR}/include/pipecat/frames/frames.hpp)
