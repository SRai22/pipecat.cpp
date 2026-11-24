# Sources of the pipecat library, one CMakeLists.txt per folder. Each lists the .cpp files of its own
# folder explicitly and adds them to the `pipecat` target. A new source file or folder must be added
# here (and to its parent's add_subdirectory() list) by hand, so nothing is compiled that review has
# not seen.

add_subdirectory(adapters)
add_subdirectory(audio)
add_subdirectory(bus)
add_subdirectory(expressive)
add_subdirectory(frames)
add_subdirectory(metrics)
add_subdirectory(observers)
add_subdirectory(pipeline)
add_subdirectory(processors)
add_subdirectory(registry)
add_subdirectory(serializers)
add_subdirectory(services)
add_subdirectory(transports)
add_subdirectory(turns)
add_subdirectory(utils)
add_subdirectory(workers)
