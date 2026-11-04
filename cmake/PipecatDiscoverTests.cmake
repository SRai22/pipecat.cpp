# pipecat_discover_boost_tests(<target>): registers every Boost.Test case of <target> as its own ctest
# test ("suite/case"), by running `<target> --list_content` after each build.
#
# The same file is the build step: `cmake -DPIPECAT_DISCOVER_EXE=... -P` writes the add_test() calls.
if(PIPECAT_DISCOVER_EXE)
  execute_process(COMMAND "${PIPECAT_DISCOVER_EXE}" --list_content
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)  # Boost writes the list to stderr
  if(_rc)
    message(FATAL_ERROR "${PIPECAT_DISCOVER_EXE} --list_content failed (${_rc}):\n${_err}")
  endif()
  string(REPLACE "\n" ";" _lines "${_out};${_err}")
  set(_names "")
  set(_depths "")
  foreach(_line IN LISTS _lines)
    # "    case_name*": four spaces per nesting level, '*' marks an enabled test.
    if(_line MATCHES "^( *)([A-Za-z0-9_]+)\\*?$")
      string(LENGTH "${CMAKE_MATCH_1}" _indent)
      math(EXPR _depth "${_indent} / 4")
      list(APPEND _names "${CMAKE_MATCH_2}")
      list(APPEND _depths ${_depth})
    endif()
  endforeach()

  set(_script "")
  list(LENGTH _names _n)
  math(EXPR _last "${_n} - 1")
  foreach(_i RANGE ${_last})
    list(GET _names ${_i} _name)
    list(GET _depths ${_i} _depth)
    set(_path_${_depth} "${_name}")
    math(EXPR _next "${_i} + 1")
    set(_is_suite FALSE)
    if(_next LESS _n)
      list(GET _depths ${_next} _next_depth)
      if(_next_depth GREATER _depth)
        set(_is_suite TRUE)
      endif()
    endif()
    if(NOT _is_suite)
      set(_full "${_path_0}")
      if(_depth GREATER 0)
        foreach(_d RANGE 1 ${_depth})
          string(APPEND _full "/${_path_${_d}}")
        endforeach()
      endif()
      string(APPEND _script
        "add_test([=[${_full}]=] \"${PIPECAT_DISCOVER_EXE}\" \"--run_test=${_full}\")\n")
    endif()
  endforeach()
  file(WRITE "${PIPECAT_DISCOVER_OUT}" "${_script}")
  return()
endif()

set(_PIPECAT_DISCOVER_SCRIPT "${CMAKE_CURRENT_LIST_FILE}")

function(pipecat_discover_boost_tests target)
  set(_found "${CMAKE_CURRENT_BINARY_DIR}/${target}_discovered.cmake")
  set(_include "${CMAKE_CURRENT_BINARY_DIR}/${target}_include.cmake")
  file(WRITE "${_include}"
    "if(EXISTS \"${_found}\")\n  include(\"${_found}\")\nelse()\n"
    "  add_test(${target}_not_built \"${target}_not_built\")\nendif()\n")
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND}
      -DPIPECAT_DISCOVER_EXE=$<TARGET_FILE:${target}> -DPIPECAT_DISCOVER_OUT=${_found}
      -P "${_PIPECAT_DISCOVER_SCRIPT}"
    BYPRODUCTS "${_found}" VERBATIM)
  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${_include}")
endfunction()
