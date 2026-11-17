# Checks scripts/build_id.cmake: the identity is stable for identical inputs and changes when
# one byte of one input changes. Inputs: SCRIPT (the build-id script), WORK (scratch directory).
cmake_minimum_required(VERSION 3.25)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/source")
file(WRITE "${WORK}/source/a.cpp" "int a() { return 1; }\n")
file(WRITE "${WORK}/source/b.cpp" "int b() { return 2; }\n")
file(WRITE "${WORK}/inputs.txt" "${WORK}/source/a.cpp\n${WORK}/source/b.cpp\n")
file(WRITE "${WORK}/context.txt" "compiler=test\n")

function(identity output)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_ROOT=${WORK}/source" "-DINPUT_LIST=${WORK}/inputs.txt"
            "-DCONTEXT_FILE=${WORK}/context.txt" "-DOUTPUT=${WORK}/build_id.hpp" -P "${SCRIPT}"
    RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "build_id.cmake failed: ${result}")
  endif()
  file(READ "${WORK}/build_id.hpp" text)
  set(${output} "${text}" PARENT_SCOPE)
endfunction()

identity(first)
identity(again)
if(NOT first STREQUAL again)
  message(FATAL_ERROR "identity is not stable for identical inputs")
endif()
# One byte of the second input changes ('2' -> '3').
file(WRITE "${WORK}/source/b.cpp" "int b() { return 3; }\n")
identity(changed)
if(first STREQUAL changed)
  message(FATAL_ERROR "identity did not change when one input byte changed")
endif()
message(STATUS "build id: stable and input-sensitive")
