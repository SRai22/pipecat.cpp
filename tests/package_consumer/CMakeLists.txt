# Builds an example against an installed pipecat package, as a downstream project would:
#   cmake -S tests/package_consumer -B build-consumer -DCMAKE_PREFIX_PATH=<install prefix>
cmake_minimum_required(VERSION 3.24)
project(pipecat_package_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(pipecat CONFIG REQUIRED)

add_executable(consumer ${CMAKE_CURRENT_SOURCE_DIR}/../../examples/hello_pipeline/main.cpp)
target_link_libraries(consumer PRIVATE pipecat::pipecat)
