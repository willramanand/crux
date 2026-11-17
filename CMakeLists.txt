cmake_minimum_required(VERSION 3.25)
project(Coval VERSION 0.3.8 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Preserve an explicitly configured pre-rename toolchain. New names take precedence.
foreach(setting LLVM_VERSION CLANG HOST_INCLUDE HOST_LIB LLD)
  if(DEFINED CAIRN_${setting} AND NOT DEFINED COVAL_${setting})
    set(COVAL_${setting} "${CAIRN_${setting}}" CACHE STRING "Migrated Cairn toolchain setting")
    message(STATUS "Migrated CAIRN_${setting} to COVAL_${setting}")
  endif()
endforeach()
set(COVAL_LLVM_VERSION "23.1.1" CACHE STRING "Tested LLVM release")
find_program(COVAL_CLANG NAMES clang clang.exe HINTS "C:/Program Files/LLVM/bin" REQUIRED)
execute_process(COMMAND "${COVAL_CLANG}" --version OUTPUT_VARIABLE CLANG_VERSION RESULT_VARIABLE CLANG_RESULT)
string(REGEX MATCH "clang version ([0-9]+\\.[0-9]+\\.[0-9]+)([ \r\n]|$)" CLANG_VERSION_MATCH "${CLANG_VERSION}")
if(NOT CLANG_RESULT EQUAL 0 OR NOT CMAKE_MATCH_1 STREQUAL COVAL_LLVM_VERSION)
  message(FATAL_ERROR "Coval requires LLVM/Clang ${COVAL_LLVM_VERSION}: ${CLANG_VERSION}")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Bootstrap compiler currently requires Clang (128-bit constant checking)")
endif()
set(COVAL_HOST_INCLUDE "$ENV{INCLUDE}" CACHE STRING "Configured Windows SDK include paths")
set(COVAL_HOST_LIB "$ENV{LIB}" CACHE STRING "Configured Windows SDK library paths")
set(COVAL_SELECTED_LLD "" CACHE INTERNAL "Matching optional Linux LLD linker" FORCE)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  get_filename_component(COVAL_LLVM_BIN "${COVAL_CLANG}" DIRECTORY)
  find_program(COVAL_LLD NAMES ld.lld-23 ld.lld HINTS "${COVAL_LLVM_BIN}")
  if(COVAL_LLD)
    execute_process(COMMAND "${COVAL_LLD}" --version OUTPUT_VARIABLE LLD_VERSION RESULT_VARIABLE LLD_RESULT)
    string(REGEX MATCH "LLD ([0-9]+\\.[0-9]+\\.[0-9]+)" LLD_VERSION_MATCH "${LLD_VERSION}")
    if(LLD_RESULT EQUAL 0 AND CMAKE_MATCH_1 STREQUAL COVAL_LLVM_VERSION)
      set(COVAL_SELECTED_LLD "${COVAL_LLD}" CACHE INTERNAL "Matching optional Linux LLD linker" FORCE)
    else()
      message(STATUS "Matching LLD unavailable; retaining the system linker: ${LLD_VERSION}")
    endif()
  endif()
endif()
option(COVAL_SANITIZE "Instrument everything with ASan + UBSan (Linux Clang)" OFF)
option(COVAL_FUZZ "Build libFuzzer frontend harnesses (Linux Clang; implies COVAL_SANITIZE)" OFF)
set(COVAL_SANITIZERS_ENABLED OFF)
if(COVAL_SANITIZE OR COVAL_FUZZ)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "COVAL_SANITIZE/COVAL_FUZZ are supported on Linux only")
  endif()
  set(COVAL_SANITIZERS_ENABLED ON)
  # Any UB report aborts, so ctest and libFuzzer see it as a failure.
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()
if(COVAL_FUZZ)
  add_compile_options(-fsanitize=fuzzer-no-link)
endif()
configure_file(src/config.hpp.in generated/config.hpp @ONLY)
# Compiler identity for cache keys: a build-time hash of every compiler source plus the build
# settings, so cache validation never needs to hash the compiler executable itself.
file(GLOB COVAL_IDENTITY_INPUTS CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.in"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/lowering/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/lowering/*.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tomlplusplus/*.hpp")
list(APPEND COVAL_IDENTITY_INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt")
list(SORT COVAL_IDENTITY_INPUTS)
string(REPLACE ";" "\n" COVAL_IDENTITY_LIST "${COVAL_IDENTITY_INPUTS}")
file(CONFIGURE OUTPUT generated/identity-inputs.txt CONTENT "${COVAL_IDENTITY_LIST}\n" @ONLY)
string(TOUPPER "${CMAKE_BUILD_TYPE}" COVAL_CONFIG_UPPER)
file(READ "${CMAKE_CURRENT_BINARY_DIR}/generated/config.hpp" COVAL_CONFIG_TEXT)
set(COVAL_IDENTITY_CONTEXT "coval-build-id-1
build_type=${CMAKE_BUILD_TYPE}
cxx=${CMAKE_CXX_COMPILER} ${CMAKE_CXX_COMPILER_VERSION}
cxx_flags=${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${COVAL_CONFIG_UPPER}}
link_flags=${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_EXE_LINKER_FLAGS_${COVAL_CONFIG_UPPER}}
sanitize=${COVAL_SANITIZERS_ENABLED} fuzz=${COVAL_FUZZ}
${COVAL_CONFIG_TEXT}")
file(CONFIGURE OUTPUT generated/identity-context.txt CONTENT "${COVAL_IDENTITY_CONTEXT}" @ONLY)
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/build_id.hpp"
  COMMAND "${CMAKE_COMMAND}" "-DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
          "-DINPUT_LIST=${CMAKE_CURRENT_BINARY_DIR}/generated/identity-inputs.txt"
          "-DCONTEXT_FILE=${CMAKE_CURRENT_BINARY_DIR}/generated/identity-context.txt"
          "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/build_id.hpp"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_id.cmake"
  DEPENDS ${COVAL_IDENTITY_INPUTS} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_id.cmake"
          "${CMAKE_CURRENT_BINARY_DIR}/generated/identity-inputs.txt"
          "${CMAKE_CURRENT_BINARY_DIR}/generated/identity-context.txt"
  COMMENT "Computing compiler build identity"
  VERBATIM)
add_library(coval_frontend STATIC src/source.cpp src/file_system.cpp src/process_capture.cpp src/source_plan.cpp src/runtime_cache.cpp src/ir_failure.cpp src/parser.cpp src/modules.cpp src/checker.cpp src/borrowing.cpp src/lowering/builder.cpp src/lowering/ir.cpp src/lowering/types.cpp src/lowering/abi.cpp src/lowering/expressions.cpp src/lowering/statements.cpp src/lowering/module.cpp src/formatter.cpp src/formatter_config.cpp src/target.cpp)
target_include_directories(coval_frontend PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(coval_frontend SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_options(coval_frontend PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_executable(covalc src/main.cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/build_id.hpp")
target_link_libraries(covalc PRIVATE coval_frontend)
target_compile_options(covalc PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_executable(coval src/project_main.cpp src/project.cpp src/format_main.cpp)
target_link_libraries(coval PRIVATE coval_frontend)
target_include_directories(coval SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_options(coval PRIVATE -Wall -Wextra -Wconversion -Wshadow)
install(TARGETS covalc coval RUNTIME DESTINATION bin)
install(FILES third_party/tomlplusplus/LICENSE third_party/tomlplusplus/NOTICE.md DESTINATION share/licenses/coval/tomlplusplus)
if(WIN32)
  # Recovery frames need headroom to report the parser's bounded nesting diagnostic.
  target_link_options(covalc PRIVATE "LINKER:/STACK:8388608")
  target_link_options(coval PRIVATE "LINKER:/STACK:8388608")
  execute_process(COMMAND "${COVAL_CLANG}" --print-runtime-dir OUTPUT_VARIABLE CLANG_RUNTIME_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
  find_library(COVAL_BUILTINS NAMES clang_rt.builtins-x86_64 HINTS "${CLANG_RUNTIME_DIR}" "${CLANG_RUNTIME_DIR}/../windows" REQUIRED NO_DEFAULT_PATH)
  target_link_libraries(coval_frontend PUBLIC "${COVAL_BUILTINS}")
endif()
include(CTest)
if(BUILD_TESTING OR COVAL_FUZZ)
  # One harness per frontend stage. With COVAL_FUZZ these are libFuzzer binaries; otherwise a
  # replay main runs them over examples/ as a portable crash regression (fuzz-replay-*).
  set(COVAL_FUZZ_STAGES lexer parser checker borrow formatter)
  set(COVAL_FUZZ_STAGE_INDEX 0)
  foreach(stage IN LISTS COVAL_FUZZ_STAGES)
    add_executable(coval-fuzz-${stage} tests/fuzz/fuzz_frontend.cpp)
    target_link_libraries(coval-fuzz-${stage} PRIVATE coval_frontend)
    target_compile_definitions(coval-fuzz-${stage} PRIVATE COVAL_FUZZ_STAGE=${COVAL_FUZZ_STAGE_INDEX})
    target_compile_options(coval-fuzz-${stage} PRIVATE -Wall -Wextra -Wconversion -Wshadow)
    if(WIN32)
      target_link_options(coval-fuzz-${stage} PRIVATE "LINKER:/STACK:8388608")
    endif()
    if(COVAL_FUZZ)
      target_compile_definitions(coval-fuzz-${stage} PRIVATE COVAL_LIBFUZZER)
      target_link_options(coval-fuzz-${stage} PRIVATE -fsanitize=fuzzer)
    elseif(BUILD_TESTING)
      add_test(NAME fuzz-replay-${stage} COMMAND coval-fuzz-${stage} "${CMAKE_CURRENT_SOURCE_DIR}/examples"
               "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions")
      set_tests_properties(fuzz-replay-${stage} PROPERTIES LABELS fast)
    endif()
    math(EXPR COVAL_FUZZ_STAGE_INDEX "${COVAL_FUZZ_STAGE_INDEX} + 1")
  endforeach()
  if(BUILD_TESTING AND NOT COVAL_FUZZ)
    # Harness self-test: a formatter self-check failure (E0902) must fail the replay.
    add_executable(coval-fuzz-formatter-inject tests/fuzz/fuzz_frontend.cpp)
    target_link_libraries(coval-fuzz-formatter-inject PRIVATE coval_frontend)
    target_compile_definitions(coval-fuzz-formatter-inject PRIVATE COVAL_FUZZ_STAGE=4
                               COVAL_FUZZ_INJECT_E0902)
    add_test(NAME fuzz-formatter-self-check COMMAND coval-fuzz-formatter-inject
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions")
    set_tests_properties(fuzz-formatter-self-check PROPERTIES LABELS fast
                         PASS_REGULAR_EXPRESSION "formatter self-check failed: injected"
                         # Printed only when the replay ran to the end instead of failing.
                         FAIL_REGULAR_EXPRESSION "replayed [0-9]+ inputs")
  endif()
endif()
if(BUILD_TESTING)
  find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
  add_executable(coval-type-tests tests/type_parser.cpp src/source.cpp src/parser.cpp src/target.cpp)
  target_include_directories(coval-type-tests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
  target_compile_options(coval-type-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(WIN32)
    target_link_options(coval-type-tests PRIVATE "LINKER:/STACK:8388608")
    target_link_libraries(coval-type-tests PRIVATE "${COVAL_BUILTINS}")
  endif()
  add_test(NAME type-parser COMMAND coval-type-tests)
  add_executable(coval-utf8-tests tests/utf8.cpp)
  target_include_directories(coval-utf8-tests PRIVATE src)
  target_compile_options(coval-utf8-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME utf8-core COMMAND coval-utf8-tests)
  add_executable(coval-utf8-probe tests/utf8_probe.cpp)
  target_include_directories(coval-utf8-probe PRIVATE src)
  target_compile_options(coval-utf8-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME utf8-oracle COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_utf8.py" "$<TARGET_FILE:coval-utf8-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-utf8-work")
  add_executable(coval-target-tests tests/target_model.cpp)
  target_link_libraries(coval-target-tests PRIVATE coval_frontend)
  target_compile_options(coval-target-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME target-model COMMAND coval-target-tests)
  add_executable(coval-ir-failure-tests tests/ir_failure.cpp)
  target_link_libraries(coval-ir-failure-tests PRIVATE coval_frontend)
  target_compile_options(coval-ir-failure-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME ir-failure COMMAND coval-ir-failure-tests "${CMAKE_CURRENT_BINARY_DIR}/test-ir-failure")
  add_executable(coval-ir-builder-tests tests/ir_builder.cpp)
  target_link_libraries(coval-ir-builder-tests PRIVATE coval_frontend)
  target_compile_options(coval-ir-builder-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME ir-builder COMMAND coval-ir-builder-tests)
  add_test(NAME lowering-escapes COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_lowering_escapes.py" "${CMAKE_CURRENT_SOURCE_DIR}/src/lowering")
  add_executable(coval-cache-tests tests/runtime_cache.cpp src/runtime_cache.cpp src/source.cpp src/file_system.cpp)
  target_include_directories(coval-cache-tests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
  target_compile_options(coval-cache-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(WIN32)
    target_link_libraries(coval-cache-tests PRIVATE "${COVAL_BUILTINS}")
  endif()
  add_test(NAME runtime-cache COMMAND coval-cache-tests "${CMAKE_CURRENT_BINARY_DIR}/test-runtime-cache")
  add_test(NAME build-id COMMAND "${CMAKE_COMMAND}"
           "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_id.cmake"
           "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/test-build-id"
           -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/build_id_test.cmake")
  add_custom_target(format-check COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py" --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --format-only VERBATIM)
  # tidy/quality need the generated build_id.hpp: build it first rather than letting check_cpp.py
  # start a nested build inside this one.
  add_custom_target(tidy COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py" --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --tidy-only
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/generated/build_id.hpp" VERBATIM)
  add_custom_target(quality COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py" --build-dir "${CMAKE_CURRENT_BINARY_DIR}"
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/generated/build_id.hpp" VERBATIM)
  add_test(NAME conformance COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:covalc>" "${CMAKE_CURRENT_BINARY_DIR}/test-work")
  add_test(NAME project-tool COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_project.py" "$<TARGET_FILE:coval>" "$<TARGET_FILE:covalc>" "${CMAKE_CURRENT_BINARY_DIR}/test-project-work")
  add_test(NAME formatter COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_formatter.py" "$<TARGET_FILE:coval>" "${CMAKE_CURRENT_BINARY_DIR}/test-formatter-work")
  # A few end-to-end compiles (codegen, link, run, diagnostics, cache) for the pre-push subset.
  # CONFIGURATIONS Fast keeps it out of a plain ctest run (conformance already covers these);
  # only `ctest -C Fast -L fast` (.githooks/pre-push) runs it.
  add_test(NAME conformance-smoke CONFIGURATIONS Fast COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:covalc>" "${CMAKE_CURRENT_BINARY_DIR}/test-smoke-work"
    CompilerTests.test_scalar_programs CompilerTests.test_negative_cases CompilerTests.test_runtime_checks
    CompilerTests.test_local_module_execution CompilerTests.test_cache_invalidation
    CompilerTests.test_aggregate_copy_semantics CompilerTests.test_aggregate_branch_values
    CompilerTests.test_aggregate_ir_gate CompilerTests.test_aggregate_scratch_reuse)
  # "fast" = everything but the full conformance run; .githooks/pre-push runs ctest -C Fast -L fast.
  set_tests_properties(type-parser utf8-core utf8-oracle target-model ir-failure ir-builder lowering-escapes runtime-cache build-id project-tool
    formatter conformance-smoke PROPERTIES LABELS fast)
endif()
