file(GLOB PIPECAT_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp)
add_executable(pipecat_tests main.cpp ${PIPECAT_TEST_SOURCES})
target_link_libraries(pipecat_tests PRIVATE pipecat::pipecat)
add_test(NAME pipecat_tests COMMAND pipecat_tests)
