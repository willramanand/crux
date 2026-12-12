# Finalize the installed pair together, before adding any test executables. Collect
# the repository inputs of generated files, never a dependency on a consuming target.
function(crux_identity_field key value)
  string(LENGTH "${key}" key_size)
  string(LENGTH "${value}" value_size)
  set(context "${context}${key_size}:${key}${value_size}:${value}\n" PARENT_SCOPE)
endfunction()

function(crux_identity_inputs)
  set(context "crux-build-id-2\n")
  foreach(setting IN ITEMS CMAKE_SYSTEM_NAME CMAKE_SYSTEM_PROCESSOR CMAKE_VERSION CMAKE_GENERATOR
          CMAKE_SYSROOT CMAKE_SYSROOT_COMPILE CMAKE_SYSROOT_LINK CMAKE_LINKER CMAKE_LINKER_TYPE
          CMAKE_AR CMAKE_RANLIB CMAKE_MSVC_RUNTIME_LIBRARY
          CRUX_CLANG CRUX_LLVM_VERSION CRUX_LINKER CRUX_SELECTED_LLD CRUX_ARCHIVER CRUX_LLVM_AR
          CRUX_RUNTIME_TRIPLE CRUX_RUNTIME_VARIANTS CRUX_RUNTIME_INCLUDES CRUX_HOST_INCLUDE
          CRUX_HOST_LIB CRUX_SANITIZE CRUX_SANITIZE_THREAD CRUX_FUZZ)
    crux_identity_field("${setting}" "${${setting}}")
  endforeach()
  foreach(lang IN ITEMS C CXX)
    foreach(prop IN ITEMS COMPILER COMPILER_ARG1 COMPILER_ID COMPILER_VERSION COMPILER_TARGET
            COMPILER_EXTERNAL_TOOLCHAIN COMPILER_FRONTEND_VARIANT STANDARD_INCLUDE_DIRECTORIES
            COMPILER_LINKER COMPILER_LINKER_ID COMPILER_LINKER_VERSION IMPLICIT_INCLUDE_DIRECTORIES
            IMPLICIT_LINK_DIRECTORIES IMPLICIT_LINK_LIBRARIES STANDARD_LIBRARIES)
      crux_identity_field("${lang}_${prop}" "${CMAKE_${lang}_${prop}}")
    endforeach()
  endforeach()

  set(inputs CMakeLists.txt scripts/build_id.cmake scripts/compiler_identity.cmake
      scripts/find_libclang.cmake scripts/link_command.cmake scripts/embed_runtime.cmake
      scripts/embed_text.cmake ${CRUX_RUNTIME_INPUTS})
  set(pending cruxc crux)
  set(visited "")
  while(pending)
    list(POP_FRONT pending target)
    if(target IN_LIST visited)
      continue()
    endif()
    list(APPEND visited "${target}")
    get_property(dir TARGET "${target}" PROPERTY SOURCE_DIR)
    foreach(prop IN ITEMS COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FLAGS INCLUDE_DIRECTORIES
            LINK_OPTIONS LINK_FLAGS LINK_DIRECTORIES LINK_LIBRARIES INTERFACE_LINK_OPTIONS
            INTERFACE_COMPILE_DEFINITIONS INTERFACE_COMPILE_OPTIONS INTERFACE_INCLUDE_DIRECTORIES
            C_STANDARD CXX_STANDARD C_EXTENSIONS CXX_EXTENSIONS POSITION_INDEPENDENT_CODE
            C_VISIBILITY_PRESET CXX_VISIBILITY_PRESET VISIBILITY_INLINES_HIDDEN LINKER_LANGUAGE
            INTERPROCEDURAL_OPTIMIZATION MSVC_RUNTIME_LIBRARY)
      get_property(value TARGET "${target}" PROPERTY "${prop}")
      if(NOT "${value}" STREQUAL "")
        crux_identity_field("${target}.${prop}" "${value}")
      endif()
    endforeach()
    # CMake 3.29+ can select a linker separately from CMAKE_LINKER. Custom
    # selections map to driver options or an executable through per-language variables.
    get_property(linker TARGET "${target}" PROPERTY LINKER_TYPE)
    if(linker MATCHES "\\$<")
      message(FATAL_ERROR "Unsupported build identity expression in ${target}.LINKER_TYPE: ${linker}")
    endif()
    if(NOT linker)
      set(linker SYSTEM)
    endif()
    crux_identity_field("${target}.LINKER_TYPE" "${linker}")
    foreach(lang IN ITEMS C CXX)
      set(mapping "CMAKE_${lang}_USING_LINKER_${linker}")
      crux_identity_field("${target}.${mapping}" "${${mapping}}")
    endforeach()
    foreach(prop IN ITEMS SOURCES LINK_DEPENDS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
      get_property(entries TARGET "${target}" PROPERTY "${prop}")
      foreach(entry IN LISTS entries)
        if(entry MATCHES "\\$<")
          message(FATAL_ERROR "Unsupported build identity expression in ${target}.${prop}: ${entry}")
        endif()
        if(prop MATCHES "LINK_LIBRARIES$")
          if(TARGET "${entry}")
            get_property(imported TARGET "${entry}" PROPERTY IMPORTED)
            if(NOT imported)
              list(APPEND pending "${entry}")
            endif()
          endif()
          continue()
        endif()
        cmake_path(ABSOLUTE_PATH entry BASE_DIRECTORY "${dir}" NORMALIZE OUTPUT_VARIABLE input)
        if(input STREQUAL CRUX_RUNTIME_INC OR input STREQUAL CRUX_NATVIS_INC)
          continue()
        endif()
        list(APPEND inputs "${input}")
        if(prop STREQUAL "SOURCES")
          file(RELATIVE_PATH relative "${CMAKE_CURRENT_SOURCE_DIR}" "${input}")
          foreach(option IN ITEMS COMPILE_FLAGS COMPILE_OPTIONS COMPILE_DEFINITIONS INCLUDE_DIRECTORIES)
            get_property(value SOURCE "${input}" TARGET_DIRECTORY "${target}" PROPERTY "${option}")
            if(NOT "${value}" STREQUAL "")
              crux_identity_field("${relative}.${option}" "${value}")
            endif()
          endforeach()
        endif()
      endforeach()
    endforeach()
  endwhile()

  # A conservative first-build include closure. Do not depend on a previous
  # compiler run, or include std sources, test fixtures or staged libraries.
  set(roots src runtime)
  foreach(vendor IN ITEMS blake3 compiler-rt core-math llvm llvm-libc tomlplusplus)
    list(APPEND roots "third_party/${vendor}")
    if(vendor STREQUAL "tomlplusplus")
      list(APPEND inputs third_party/tomlplusplus/NOTICE.md)
    else()
      list(APPEND inputs "third_party/${vendor}/MANIFEST")
    endif()
  endforeach()
  foreach(root IN LISTS roots)
    file(GLOB_RECURSE headers CONFIGURE_DEPENDS "${root}/*.h" "${root}/*.hpp" "${root}/*.in"
         "${root}/*.inc" "${root}/*.def")
    list(APPEND inputs ${headers})
  endforeach()

  set(paths "")
  foreach(input IN LISTS inputs)
    cmake_path(ABSOLUTE_PATH input NORMALIZE)
    file(RELATIVE_PATH relative "${CMAKE_CURRENT_SOURCE_DIR}" "${input}")
    if(NOT EXISTS "${input}" OR IS_DIRECTORY "${input}" OR IS_ABSOLUTE "${relative}"
       OR relative MATCHES "^\\.\\./|[;\r\n]|\\[|\\]|\\\\")
      message(FATAL_ERROR "Invalid compiler identity input: ${input}")
    endif()
    list(APPEND paths "${relative}")
  endforeach()
  list(REMOVE_DUPLICATES paths)
  list(SORT paths)
  list(JOIN paths "\n" manifest)
  set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(CONFIGURE OUTPUT "${generated}/identity-inputs.txt" CONTENT "@manifest@\n" @ONLY NEWLINE_STYLE UNIX)
  list(TRANSFORM paths PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")

  # clang-tidy reads every configuration in compile_commands.json. Keep a
  # concrete rule for each header so one build can prepare all of them.
  set(headers "")
  if(CMAKE_CONFIGURATION_TYPES)
    foreach(config IN LISTS CMAKE_CONFIGURATION_TYPES)
      crux_identity_rule("${config}" "${generated}/${config}")
      list(APPEND headers "${generated}/${config}/build_id.hpp")
    endforeach()
    string(APPEND generated "/$<CONFIG>")
  else()
    crux_identity_rule("${CMAKE_BUILD_TYPE}" "${generated}")
    list(APPEND headers "${generated}/build_id.hpp")
  endif()
  foreach(target IN ITEMS cruxc crux)
    target_sources(${target} PRIVATE "${generated}/build_id.hpp")
    if(CMAKE_CONFIGURATION_TYPES)
      target_include_directories(${target} BEFORE PRIVATE "${generated}")
    endif()
  endforeach()
  set(CRUX_BUILD_ID_HEADERS "${headers}" PARENT_SCOPE)
endfunction()

function(crux_identity_rule config directory)
  string(TOUPPER "${config}" upper)
  crux_identity_field(config "${config}")
  foreach(flag IN ITEMS C_FLAGS CXX_FLAGS EXE_LINKER_FLAGS STATIC_LINKER_FLAGS)
    crux_identity_field("${flag}" "${CMAKE_${flag}}")
    crux_identity_field("${flag}_${upper}" "${CMAKE_${flag}_${upper}}")
  endforeach()
  foreach(target IN LISTS visited)
    foreach(prop IN ITEMS LINK_FLAGS STATIC_LIBRARY_FLAGS INTERPROCEDURAL_OPTIMIZATION)
      get_property(value TARGET "${target}" PROPERTY "${prop}_${upper}")
      if(NOT "${value}" STREQUAL "")
        crux_identity_field("${target}.${prop}_${upper}" "${value}")
      endif()
    endforeach()
  endforeach()
  file(CONFIGURE OUTPUT "${directory}/identity-context.txt" CONTENT "@context@" @ONLY NEWLINE_STYLE UNIX)
  set(controls "${CMAKE_CURRENT_BINARY_DIR}/generated")
  set(header "${directory}/build_id.hpp")
  add_custom_command(
    OUTPUT "${header}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DINPUT_LIST=${controls}/identity-inputs.txt" "-DCONTEXT_FILE=${directory}/identity-context.txt"
            "-DCONFIG_HEADER=${controls}/config.hpp" "-DASAN_HEADER=${CRUX_ASAN_OPTIONS_H}"
            "-DOUTPUT=${header}" -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_id.cmake"
    DEPENDS ${paths} "${controls}/identity-inputs.txt" "${directory}/identity-context.txt"
            "${controls}/config.hpp" ${CRUX_ASAN_OPTIONS_H}
    COMMENT "Computing compiler build identity (${config})"
    VERBATIM)
endfunction()

crux_identity_inputs()
