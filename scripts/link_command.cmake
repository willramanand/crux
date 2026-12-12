# Configure-time native link command (docs/architecture/fast-builds.md "Runtime + link").
# cruxc spawns the linker directly instead of the clang driver: the driver's own `-###` line
# for a placeholder link is captured once here, so the library list, CRT objects and search
# paths are exactly what the driver would pass. At build time cruxc replaces the placeholder
# input with its objects and the placeholder output with the staged executable.
#
# Sets CRUX_RUNTIME_TRIPLE (empty: no native backend on this host), CRUX_LINKER and
# CRUX_LINK_ARGUMENTS_CXX (C++ initializer text for src/config.hpp.in).
set(CRUX_RUNTIME_TRIPLE "")
set(CRUX_LINKER "")
set(CRUX_LINK_ARGUMENTS_CXX "")
set(CRUX_HAS_HOST_LIB 0)
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" crux_host_processor)
if(NOT crux_host_processor MATCHES "^(amd64|x86_64)$")
  message(STATUS "No native Crux backend for ${CMAKE_SYSTEM_PROCESSOR}; check-only compiler")
  return()
endif()
set(crux_link_input "crux-link-input.o")
if(WIN32)
  set(CRUX_RUNTIME_TRIPLE "x86_64-pc-windows-msvc")
  set(crux_link_output "crux-link-output.exe")
  # 8 MiB main stack, the Linux/macOS default: values up to the 1 MiB storage limit live in
  # frames. Overflow still faults on the guard page (__chkstk probes).
  # Vendored C step 6c (D-C39): dead sections out, also in /DEBUG builds. An explicit /OPT:REF
  # overrides the /OPT:NOREF that /DEBUG implies, and lld-link turns ICF on with it; /OPT:ICF
  # states that, so the line no longer depends on the implied default.
  set(crux_link_flags -fuse-ld=lld "-Wl,/OPT:REF" "-Wl,/OPT:ICF" "-Wl,/STACK:8388608"
      "-Wl,/Brepro")
  foreach(path IN LISTS CRUX_HOST_LIB)
    if(path)
      list(APPEND crux_link_flags "-L${path}")
      set(CRUX_HAS_HOST_LIB 1)
    endif()
  endforeach()
  # LIB set: the driver adds no SDK paths of its own (lld-link would read LIB); the -L list
  # above names them explicitly, so a cruxc started outside a vcvars shell links the same.
  set(crux_link_environment "LIB=${CRUX_HOST_LIB}")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CRUX_RUNTIME_TRIPLE "x86_64-unknown-linux-gnu")
  set(crux_link_output "crux-link-output")
  set(crux_link_flags "-Wl,--gc-sections")
  if(CRUX_SELECTED_LLD)
    # D-C39: safe ICF (ld.lld only) folds just the sections the objects' address-significance
    # tables say are never compared by address (Crux objects carry none yet: never folded).
    list(APPEND crux_link_flags "--ld-path=${CRUX_SELECTED_LLD}" "-Wl,--icf=safe")
  endif()
  set(crux_link_environment "CRUX_LINK_CAPTURE=1")
else()
  message(STATUS "No native Crux backend for ${CMAKE_SYSTEM_NAME}; check-only compiler")
  return()
endif()
set(crux_capture_dir "${CMAKE_CURRENT_BINARY_DIR}/link-capture")
file(MAKE_DIRECTORY "${crux_capture_dir}")
file(TOUCH "${crux_capture_dir}/${crux_link_input}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "${crux_link_environment}"
          "${CRUX_CLANG}" "-###" -target "${CRUX_RUNTIME_TRIPLE}" ${crux_link_flags}
          "${crux_link_input}" -o "${crux_link_output}"
  WORKING_DIRECTORY "${crux_capture_dir}"
  OUTPUT_VARIABLE crux_capture_out ERROR_VARIABLE crux_capture_err RESULT_VARIABLE crux_capture_result)
if(NOT crux_capture_result EQUAL 0)
  message(FATAL_ERROR "clang -### link capture failed: ${crux_capture_err}")
endif()
string(REPLACE "\r" "" crux_capture_text "${crux_capture_out}\n${crux_capture_err}")
string(REPLACE ";" "<semicolon>" crux_capture_text "${crux_capture_text}")
string(REPLACE "\n" ";" crux_capture_lines "${crux_capture_text}")
set(crux_link_line "")
foreach(line IN LISTS crux_capture_lines)
  if(line MATCHES "\"${crux_link_input}\"")
    if(crux_link_line)
      message(FATAL_ERROR "clang -### printed more than one link line:\n${crux_capture_err}")
    endif()
    set(crux_link_line "${line}")
  endif()
endforeach()
if(NOT crux_link_line)
  message(FATAL_ERROR "clang -### printed no link line:\n${crux_capture_err}")
endif()
if(crux_link_line MATCHES "<semicolon>")
  message(FATAL_ERROR "link line contains ';' (unsupported in a configured path):\n${crux_link_line}")
endif()
string(REGEX MATCHALL "\"([^\"\\\\]|\\\\.)*\"" crux_link_tokens "${crux_link_line}")
set(crux_link_arguments "")
set(crux_inputs 0)
set(crux_outputs 0)
set(crux_first TRUE)
foreach(token IN LISTS crux_link_tokens)
  string(REGEX REPLACE "^\"(.*)\"$" "\\1" token "${token}")
  # clang -### escapes `"`, `\` and `$` (llvm::sys::printArg) with a backslash: drop each one.
  string(REGEX REPLACE "\\\\(.)" "\\1" token "${token}")
  if(crux_first)
    set(crux_first FALSE)
    file(TO_CMAKE_PATH "${token}" CRUX_LINKER)
    if(WIN32 AND NOT CRUX_LINKER MATCHES "\\.[Ee][Xx][Ee]$")
      string(APPEND CRUX_LINKER ".exe")
    endif()
    continue()
  endif()
  # Search paths must not depend on the build's working directory.
  if(token MATCHES "^[-/][Ll][Ii][Bb][Pp][Aa][Tt][Hh]:(.*)$")
    if(NOT IS_ABSOLUTE "${CMAKE_MATCH_1}")
      message(STATUS "Link capture: dropped relative ${token}")
      continue()
    endif()
  endif()
  if(token STREQUAL crux_link_input)
    math(EXPR crux_inputs "${crux_inputs} + 1")
  endif()
  if(token MATCHES "${crux_link_output}$")
    math(EXPR crux_outputs "${crux_outputs} + 1")
  endif()
  string(APPEND CRUX_LINK_ARGUMENTS_CXX "R\"crux(${token})crux\", ")
endforeach()
if(NOT crux_inputs EQUAL 1 OR NOT crux_outputs EQUAL 1)
  message(FATAL_ERROR "link capture: expected one input and one output placeholder:\n${crux_link_line}")
endif()
# H1.5 (D82, D510): each sanitizer set's driver line (`-fsanitize=<set>`), kept as the arguments
# it adds to the plain line, in the driver's order, appended by cruxc for `--sanitize=<set>`.
# Windows: runtime import libs + thunks; `-debug` / `-incremental:no` are dropped (cruxc's --debug
# level owns /DEBUG); the ASan DLL path is the import lib's directory, absolute: cruxc copies it
# beside the output. Linux (slice 5b, D512): the static runtime archives (--whole-archive), the
# --dynamic-list and the runtime's libraries, all absolute, nothing copied. A token the plain
# line already holds is dropped (`--no-as-needed`: the plain line ends in that state, so the
# appended libs see it too). Slice 5d (D516): `fuzzer` adds libFuzzer (whole archive, its own
# `main`; static CRT on Windows like the plain line's libcmt), `address,fuzzer` both runtimes.
# A set whose runtime file is missing gets no line (E0816 at build, absent from capabilities).
function(crux_capture_sanitizer flag out_args)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env "${crux_link_environment}"
            "${CRUX_CLANG}" "-###" -target "${CRUX_RUNTIME_TRIPLE}" ${crux_link_flags}
            "-fsanitize=${flag}" "${crux_link_input}" -o "${crux_link_output}"
    WORKING_DIRECTORY "${crux_capture_dir}"
    OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE result)
  set(${out_args} "" PARENT_SCOPE)
  if(NOT result EQUAL 0)
    message(STATUS "Link capture: clang -### -fsanitize=${flag} failed; --sanitize=${flag} off")
    return()
  endif()
  string(REPLACE "\r" "" text "${out}\n${err}")
  string(REPLACE ";" "<semicolon>" text "${text}")
  string(REPLACE "\n" ";" lines "${text}")
  set(line "")
  foreach(candidate IN LISTS lines)
    if(candidate MATCHES "\"${crux_link_input}\"")
      set(line "${candidate}")
    endif()
  endforeach()
  string(REGEX MATCHALL "\"([^\"\\\\]|\\\\.)*\"" tokens "${line}")
  set(args "")
  set(asan_dll "")
  set(asan_archive "")
  set(fuzzer_archive "")
  set(tsan_archive "")
  foreach(token IN LISTS tokens)
    if(token IN_LIST crux_link_tokens)
      continue()
    endif()
    string(REGEX REPLACE "^\"(.*)\"$" "\\1" token "${token}")
    string(REGEX REPLACE "\\\\(.)" "\\1" token "${token}")
    if(token MATCHES "^[-/]([Dd][Ee][Bb][Uu][Gg]|[Ii][Nn][Cc][Rr][Ee][Mm][Ee][Nn][Tt][Aa][Ll])")
      continue()
    endif()
    if(token MATCHES "clang_rt\\.asan_dynamic-x86_64\\.lib$")
      get_filename_component(dir "${token}" DIRECTORY)
      file(TO_CMAKE_PATH "${dir}/clang_rt.asan_dynamic-x86_64.dll" asan_dll)
    endif()
    # Ubuntu suffixes the archive name. Upstream puts the target in the directory.
    if(token MATCHES "libclang_rt\\.asan(-x86_64)?\\.a$")
      set(asan_archive "${token}")
    endif()
    if(token MATCHES "libclang_rt\\.tsan(-x86_64)?\\.a$")
      set(tsan_archive "${token}")
    endif()
    if(token MATCHES "^(-wholearchive:)?(.*(lib)?clang_rt\\.fuzzer(-x86_64)?\\.(lib|a))$")
      set(fuzzer_archive "${CMAKE_MATCH_2}")
    endif()
    string(APPEND args "R\"crux(${token})crux\", ")
  endforeach()
  if(flag MATCHES "address")
    if(WIN32)
      if(NOT asan_dll OR NOT IS_ABSOLUTE "${asan_dll}" OR NOT EXISTS "${asan_dll}")
        message(STATUS "Link capture: no ASan runtime DLL (${asan_dll}); --sanitize=${flag} off")
        return()
      endif()
      set(CRUX_ASAN_DLL "${asan_dll}" PARENT_SCOPE)
    elseif(NOT asan_archive OR NOT IS_ABSOLUTE "${asan_archive}" OR NOT EXISTS "${asan_archive}")
      message(STATUS "Link capture: no ASan runtime archive (${asan_archive}); --sanitize=${flag} off")
      return()
    endif()
  endif()
  if(flag STREQUAL "thread" AND
     (NOT tsan_archive OR NOT IS_ABSOLUTE "${tsan_archive}" OR NOT EXISTS "${tsan_archive}"))
    message(STATUS "Link capture: no TSan runtime archive (${tsan_archive}); --sanitize=thread off")
    return()
  endif()
  if(flag MATCHES "fuzzer" AND
     (NOT fuzzer_archive OR NOT IS_ABSOLUTE "${fuzzer_archive}" OR NOT EXISTS "${fuzzer_archive}"))
    message(STATUS "Link capture: no libFuzzer archive (${fuzzer_archive}); --sanitize=${flag} off")
    return()
  endif()
  set(${out_args} "${args}" PARENT_SCOPE)
  list(APPEND CRUX_HOST_SANITIZERS "${flag}")
  set(CRUX_HOST_SANITIZERS "${CRUX_HOST_SANITIZERS}" PARENT_SCOPE)
endfunction()
set(CRUX_ASAN_DLL "")
set(CRUX_HOST_SANITIZERS "")
crux_capture_sanitizer(address CRUX_LINK_ASAN_ARGUMENTS_CXX)
if(WIN32)
  # D516: on COFF the SanitizerCoverage section bounds (`__start___sancov_cntrs`, ...) come from
  # the ASan / UBSan runtime thunks, not libFuzzer: plain `-fsanitize=fuzzer` does not link
  # (clang's driver line fails the same way). Windows fuzzes with address,fuzzer only.
  set(CRUX_LINK_FUZZER_ARGUMENTS_CXX "")
  message(STATUS "Link capture: --sanitize=fuzzer off on Windows (use address,fuzzer)")
else()
  crux_capture_sanitizer(fuzzer CRUX_LINK_FUZZER_ARGUMENTS_CXX)
endif()
crux_capture_sanitizer("address,fuzzer" CRUX_LINK_ASAN_FUZZER_ARGUMENTS_CXX)
# R8.2 (D-R8.11): TSan for Crux programs on Linux only (LLVM ships no Windows TSan runtime);
# the static runtime archive like ASan's (D512).
if(WIN32 OR APPLE)
  set(CRUX_LINK_TSAN_ARGUMENTS_CXX "")
else()
  crux_capture_sanitizer(thread CRUX_LINK_TSAN_ARGUMENTS_CXX)
endif()
# RF2.a1 (library-output.md): the driver's `-shared` line, whole (same linker), for `--lib shared`.
# Windows: `-dll` + the DLL CRT entry; the driver's own `-implib:` is dropped (cruxc names the
# import library). Linux: `-shared`, PIC crt objects. Empty = shared libraries unavailable.
set(CRUX_LINK_SHARED_ARGUMENTS_CXX "")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "${crux_link_environment}"
          "${CRUX_CLANG}" "-###" -target "${CRUX_RUNTIME_TRIPLE}" ${crux_link_flags} -shared
          "${crux_link_input}" -o "${crux_link_output}"
  WORKING_DIRECTORY "${crux_capture_dir}"
  OUTPUT_VARIABLE crux_shared_out ERROR_VARIABLE crux_shared_err RESULT_VARIABLE crux_shared_result)
if(crux_shared_result EQUAL 0)
  string(REPLACE "\r" "" crux_shared_text "${crux_shared_out}\n${crux_shared_err}")
  string(REPLACE ";" "<semicolon>" crux_shared_text "${crux_shared_text}")
  string(REPLACE "\n" ";" crux_shared_lines "${crux_shared_text}")
  set(crux_shared_line "")
  foreach(line IN LISTS crux_shared_lines)
    if(line MATCHES "\"${crux_link_input}\"")
      set(crux_shared_line "${line}")
    endif()
  endforeach()
  string(REGEX MATCHALL "\"([^\"\\\\]|\\\\.)*\"" crux_shared_tokens "${crux_shared_line}")
  set(crux_shared_first TRUE)
  foreach(token IN LISTS crux_shared_tokens)
    string(REGEX REPLACE "^\"(.*)\"$" "\\1" token "${token}")
    string(REGEX REPLACE "\\\\(.)" "\\1" token "${token}")
    if(crux_shared_first)
      set(crux_shared_first FALSE)
      continue()
    endif()
    if(token MATCHES "^[-/][Ll][Ii][Bb][Pp][Aa][Tt][Hh]:(.*)$")
      if(NOT IS_ABSOLUTE "${CMAKE_MATCH_1}")
        continue()
      endif()
    endif()
    if(token MATCHES "^[-/][Ii][Mm][Pp][Ll][Ii][Bb]:")
      continue()
    endif()
    string(APPEND CRUX_LINK_SHARED_ARGUMENTS_CXX "R\"crux(${token})crux\", ")
  endforeach()
else()
  message(STATUS "Link capture: clang -### -shared failed; --lib shared off")
endif()
# RF2.a1: static libraries. Windows: lld-link's own `/lib` mode (llvm-lib); Linux: llvm-ar
# beside clang / the selected ld.lld. Empty = static libraries unavailable.
set(CRUX_ARCHIVER "")
if(WIN32)
  set(CRUX_ARCHIVER "${CRUX_LINKER}")
else()
  get_filename_component(crux_clang_dir "${CRUX_CLANG}" DIRECTORY)
  set(crux_archiver_hints "${crux_clang_dir}")
  if(CRUX_SELECTED_LLD)
    get_filename_component(crux_lld_dir "${CRUX_SELECTED_LLD}" DIRECTORY)
    list(APPEND crux_archiver_hints "${crux_lld_dir}")
  endif()
  string(REGEX MATCH "^[0-9]+" crux_llvm_major "${CRUX_LLVM_VERSION}")
  find_program(CRUX_LLVM_AR NAMES "llvm-ar-${crux_llvm_major}" llvm-ar HINTS ${crux_archiver_hints}
               NO_CACHE)
  if(CRUX_LLVM_AR)
    set(CRUX_ARCHIVER "${CRUX_LLVM_AR}")
  else()
    message(STATUS "Link capture: no llvm-ar; --lib static off")
  endif()
endif()
if(NOT EXISTS "${CRUX_LINKER}")
  message(FATAL_ERROR "link capture: linker ${CRUX_LINKER} does not exist")
endif()
if(WIN32)
  execute_process(COMMAND "${CRUX_LINKER}" --version OUTPUT_VARIABLE crux_linker_version
                  RESULT_VARIABLE crux_linker_result)
  if(NOT crux_linker_result EQUAL 0 OR NOT crux_linker_version MATCHES "LLD ${CRUX_LLVM_VERSION}")
    message(FATAL_ERROR "Crux requires lld-link ${CRUX_LLVM_VERSION}: ${crux_linker_version}")
  endif()
endif()
message(STATUS "Native link: ${CRUX_LINKER}")
