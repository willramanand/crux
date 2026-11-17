# Computes the compiler build identity from the exact sources and build settings.
# Invoked at build time (not configure time) so an edited source always changes the identity
# before the compiler links; the header is rewritten only when the identity changes.
# Inputs: SOURCE_ROOT, INPUT_LIST (file of source paths), CONTEXT_FILE, OUTPUT.
cmake_minimum_required(VERSION 3.25)
file(STRINGS "${INPUT_LIST}" inputs)
file(READ "${CONTEXT_FILE}" record)
foreach(input IN LISTS inputs)
  file(SHA256 "${input}" digest)
  file(RELATIVE_PATH relative "${SOURCE_ROOT}" "${input}")
  string(LENGTH "${relative}" length)
  string(APPEND record "\n${length}:${relative}:${digest}")
endforeach()
string(SHA256 identity "${record}")
set(text "#pragma once\n#define COVAL_BUILD_ID \"${identity}\"\n")
if(EXISTS "${OUTPUT}")
  file(READ "${OUTPUT}" previous)
  if(previous STREQUAL text)
    return()
  endif()
endif()
file(WRITE "${OUTPUT}" "${text}")
