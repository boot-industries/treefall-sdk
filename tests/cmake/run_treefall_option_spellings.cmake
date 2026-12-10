# SPDX-License-Identifier: MIT
# TREEFALL_ build-option spellings (cmake/TreefallOptions.cmake) must seed the
# physical options the build reads, and the TREEFALL_ spelling must win when a
# configure is given both spellings.
if(NOT DEFINED sdk_source_dir OR NOT DEFINED binary_dir)
  message(FATAL_ERROR "Missing Treefall option spelling paths")
endif()

function(run_checked)
  execute_process(
    COMMAND ${ARGV}
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr)
  if(NOT _result EQUAL 0)
    message(FATAL_ERROR
      "Command failed (${_result}): ${ARGV}\nstdout:\n${_stdout}\nstderr:\n${_stderr}")
  endif()
endfunction()

function(expect_cache_entries build_dir)
  file(STRINGS "${build_dir}/CMakeCache.txt" _cache)
  foreach(_entry IN LISTS ARGN)
    list(FIND _cache "${_entry}" _index)
    if(_index EQUAL -1)
      message(FATAL_ERROR "Expected cache entry '${_entry}' in ${build_dir}/CMakeCache.txt")
    endif()
  endforeach()
endfunction()

file(REMOVE_RECURSE "${binary_dir}")
file(MAKE_DIRECTORY "${binary_dir}")

set(_common_args
  -DCMAKE_BUILD_TYPE=Debug
  -DTREEFALL_ENABLE_ADAPTERS=OFF
  -DTREEFALL_SNDFILE_PROVIDER=None
  -DTREEFALL_ENABLE_ASAN=OFF
  -DTREEFALL_ENABLE_UBSAN=OFF)

set(_treefall_only "${binary_dir}/treefall_only")
run_checked("${CMAKE_COMMAND}" -S "${sdk_source_dir}" -B "${_treefall_only}" -G Ninja
  ${_common_args}
  -DTREEFALL_WITH_TESTS=OFF
  -DTREEFALL_ENABLE_AUDIO_CALLBACK_TIMING=ON
  -DTREEFALL_ENABLE_LTO=ON)
expect_cache_entries("${_treefall_only}"
  "ORP_WITH_TESTS:BOOL=OFF"
  "ORPHEUS_ENABLE_ADAPTERS:BOOL=OFF"
  "ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING:BOOL=ON"
  "ENABLE_LTO:BOOL=ON"
  "ORPHEUS_SNDFILE_PROVIDER:STRING=None"
  "ORP_ENABLE_ASAN:BOOL=OFF")

set(_both_spellings "${binary_dir}/both_spellings")
run_checked("${CMAKE_COMMAND}" -S "${sdk_source_dir}" -B "${_both_spellings}" -G Ninja
  ${_common_args}
  -DORP_WITH_TESTS=ON
  -DTREEFALL_WITH_TESTS=OFF)
expect_cache_entries("${_both_spellings}" "ORP_WITH_TESTS:BOOL=OFF")
