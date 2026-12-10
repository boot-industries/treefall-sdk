# SPDX-License-Identifier: MIT
function(orpheus_stage_runtime_dlls_in_directory)
  if(WIN32 AND ORP_BUILD_SHARED_CORE)
    get_property(_orpheus_directory_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_orpheus_target IN LISTS _orpheus_directory_targets)
      get_target_property(_orpheus_target_type "${_orpheus_target}" TYPE)
      if(_orpheus_target_type STREQUAL "EXECUTABLE")
        add_custom_command(TARGET ${_orpheus_target} POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
                  $<TARGET_RUNTIME_DLLS:${_orpheus_target}>
                  $<TARGET_FILE:orpheus_abi_runtime>
                  $<TARGET_FILE:orpheus_session>
                  $<TARGET_FILE:orpheus_clipgrid>
                  $<TARGET_FILE:orpheus_render>
                  $<TARGET_FILE_DIR:${_orpheus_target}>
          COMMAND_EXPAND_LISTS)
      endif()
    endforeach()
  endif()
endfunction()

# orpheus_add_gtest(<target> [SOURCES <files>...] [LIBS <libs>...] [INCLUDES <dirs>...]
#                   [LABELS "<a;b>"] [OWN_MAIN] [RT_GUARD])
# SOURCES defaults to <target>.cpp. OWN_MAIN links GTest::gtest without GTest::gtest_main.
function(orpheus_add_gtest target)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "OWN_MAIN;RT_GUARD" "LABELS" "SOURCES;LIBS;INCLUDES")
  if(NOT ARG_SOURCES)
    set(ARG_SOURCES ${target}.cpp)
  endif()
  add_executable(${target} ${ARG_SOURCES})
  set(_gtest GTest::gtest)
  if(NOT ARG_OWN_MAIN)
    list(APPEND _gtest GTest::gtest_main)
  endif()
  target_link_libraries(${target} PRIVATE ${ARG_LIBS} ${_gtest})
  if(ARG_RT_GUARD)
    target_link_libraries(${target} PRIVATE orpheus_test_rt_guard)
  endif()
  if(ARG_INCLUDES)
    target_include_directories(${target} PRIVATE ${ARG_INCLUDES})
  endif()
  add_test(NAME ${target} COMMAND ${target})
  if(ARG_LABELS)
    set_tests_properties(${target} PROPERTIES LABELS "${ARG_LABELS}")
  endif()
endfunction()
set(ORPHEUS_TEST_SOURCES
  abi_smoke.cpp
  adm_entity_graph.cpp
  render_tracks.cpp
  render_tracks_basic.cpp
  json_minhost_bridge_tests.cpp
  session_graph_ownership.cpp
  session_graph_invariants.cpp
  session_graph_scenes.cpp
  session_roundtrip.cpp
  session_api.cpp
  filename_rules.cpp
  otio_reconform_plan.cpp
  dsp/oscillator_test.cpp
)

if(TARGET reaper_orpheus)
  list(APPEND ORPHEUS_TEST_SOURCES reaper_adapter.cpp)
endif()

add_library(orpheus_test_rt_guard OBJECT support/rt_guard.cpp)

add_executable(orpheus_tests ${ORPHEUS_TEST_SOURCES})

target_link_libraries(orpheus_tests
  PRIVATE
    Orpheus::core
    GTest::gtest_main
)
target_link_libraries(orpheus_tests PRIVATE orpheus_test_rt_guard)

if(ORPHEUS_THREADS_TARGET)
  target_link_libraries(orpheus_tests PRIVATE ${ORPHEUS_THREADS_TARGET})
endif()

target_compile_definitions(orpheus_tests
  PRIVATE
    ORPHEUS_SESSION_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/session"
)

if(TARGET reaper_orpheus)
  target_link_libraries(orpheus_tests PRIVATE reaper_orpheus)
endif()

target_include_directories(orpheus_tests
  PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/tests
    ${CMAKE_SOURCE_DIR}/adapters/reaper/include
    ${CMAKE_SOURCE_DIR}/adapters/shared
)

include(${CMAKE_SOURCE_DIR}/cmake/CompilerWarnings.cmake)
orpheus_enable_warnings(orpheus_tests)


add_test(NAME orpheus_tests COMMAND orpheus_tests)
set_tests_properties(orpheus_tests PROPERTIES LABELS "fast;unit")

if(TARGET Orpheus::diagnostics)
  add_executable(verify_diagnostics_standalone
    verify_diagnostics_standalone.cpp
  )
  target_link_libraries(verify_diagnostics_standalone PRIVATE Orpheus::diagnostics)
  orpheus_enable_warnings(verify_diagnostics_standalone)
  add_test(NAME verify_diagnostics_standalone COMMAND verify_diagnostics_standalone)
endif()

if(TARGET Orpheus::audio_utils)
  add_executable(verify_audio_utils_standalone
    verify_audio_utils_standalone.cpp
  )
  target_link_libraries(verify_audio_utils_standalone PRIVATE Orpheus::audio_utils)
  orpheus_enable_warnings(verify_audio_utils_standalone)
  add_test(NAME verify_audio_utils_standalone COMMAND verify_audio_utils_standalone)
endif()

# M2: Real-time infrastructure tests
if(ORPHEUS_ENABLE_REALTIME)
  add_subdirectory(common)
  add_subdirectory(transport)
  if(TARGET orpheus_audio_io)
    add_subdirectory(audio_io)
  endif()
  if(TARGET orpheus_routing)
    add_subdirectory(routing)
  endif()
endif()

# The realtime, docs and version gates below run through Python; configuring
# without an interpreter must fail rather than silently drop them.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
# ORP134 G1: the streaming-reader migration landed, so the audit runs as the
# STRICT gate (ORP136 §2.1 / §4 "fail closed on realtime"): a reintroduced
# audio-thread read is a hard failure, not a tracked-debt report.
add_test(NAME realtime_static_audit
  COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tools/realtime_audit.py
    --root ${CMAKE_SOURCE_DIR}
    --fail-known-debt)


add_test(NAME realtime_static_audit_unit
  COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/realtime_audit_test.py)
set_tests_properties(realtime_static_audit_unit PROPERTIES LABELS "fast;unit")
# ORP133 G6: docs-path validation (broken internal links, references to the
# extracted apps/clip-composer subdir, removed CMake options).
add_test(NAME docs_path_audit
  COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tools/docs_path_audit.py
    --root ${CMAKE_SOURCE_DIR})

add_test(NAME version_contract
  COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tools/version_contract.py
    --check)

# Session tests (including Scene Manager)
add_subdirectory(session)

if(ORPHEUS_ENABLE_EXTENDED_TESTS)

# treefall_add_package_test(<name> SCRIPT <run_*.cmake> STEM <stem> [SOURCE_DIR <dir>]
#                           [INSTALLS] [KEEP_WITH_ASIO] [ARGS <-D...>...])
# binary_dir is ${CMAKE_BINARY_DIR}/tests/<stem>_build. INSTALLS adds sdk_build_dir, build_type and
# install_prefix (${CMAKE_BINARY_DIR}/tests/<stem>_prefix), and disables the test in a Windows tree
# with the source-only ASIO backend (it refuses to install) unless KEEP_WITH_ASIO is given.
function(treefall_add_package_test name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "INSTALLS;KEEP_WITH_ASIO" "SCRIPT;STEM;SOURCE_DIR" "ARGS")
  set(_args -Dbinary_dir=${CMAKE_BINARY_DIR}/tests/${ARG_STEM}_build)
  if(ARG_SOURCE_DIR)
    list(APPEND _args -Dsource_dir=${ARG_SOURCE_DIR})
  endif()
  if(ARG_INSTALLS)
    list(APPEND _args -Dsdk_build_dir=${CMAKE_BINARY_DIR} -Dbuild_type=$<CONFIG>
         -Dinstall_prefix=${CMAKE_BINARY_DIR}/tests/${ARG_STEM}_prefix)
  endif()
  add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} ${_args} ${ARG_ARGS}
           -P ${CMAKE_SOURCE_DIR}/tests/cmake/${ARG_SCRIPT})
  set_tests_properties(${name} PROPERTIES LABELS "extended;package")
  if(ARG_INSTALLS AND NOT ARG_KEEP_WITH_ASIO AND WIN32 AND ORPHEUS_ENABLE_ASIO)
    set_tests_properties(${name} PROPERTIES DISABLED ON)
  endif()
endfunction()

treefall_add_package_test(cmake_sndfile_provider_matrix
  SCRIPT run_sndfile_provider_matrix.cmake
  STEM sndfile_provider_matrix
  ARGS -Dsdk_source_dir=${CMAKE_SOURCE_DIR}
       -Dfixture_dir=${CMAKE_SOURCE_DIR}/tests/cmake/sndfile_provider_matrix)

treefall_add_package_test(cmake_rejects_unsupported_audio_backends
  SCRIPT run_audio_backend_matrix.cmake
  STEM audio_backend_invalid
  ARGS -Dsdk_source_dir=${CMAKE_SOURCE_DIR}
       -Dfixture_dir=${CMAKE_SOURCE_DIR}/tests/cmake/audio_backend_matrix
       -DMATRIX_MODE=invalid)

treefall_add_package_test(cmake_native_backend_disable
  SCRIPT run_audio_backend_matrix.cmake
  STEM audio_backend_native
  ARGS -Dsdk_source_dir=${CMAKE_SOURCE_DIR}
       -Dfixture_dir=${CMAKE_SOURCE_DIR}/tests/cmake/audio_backend_matrix
       -DMATRIX_MODE=native)

treefall_add_package_test(cmake_treefall_option_spellings
  SCRIPT run_treefall_option_spellings.cmake
  STEM treefall_option_spellings
  ARGS -Dsdk_source_dir=${CMAKE_SOURCE_DIR})

treefall_add_package_test(cmake_find_package
  SCRIPT run_find_package.cmake
  STEM find_package
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/cmake/find_package
  INSTALLS
  ARGS -Drequired_version=${PROJECT_VERSION}
       -Drun_discovery_matrix=ON
       -DEXPECTED_REALTIME=${ORPHEUS_ENABLE_REALTIME}
       -DEXPECTED_COREAUDIO=$<TARGET_EXISTS:orpheus_audio_driver_coreaudio>
       -DEXPECTED_WASAPI=$<TARGET_EXISTS:orpheus_audio_driver_wasapi>)

treefall_add_package_test(cmake_package_runtime_consumer
  SCRIPT run_find_package.cmake
  STEM package_runtime_consumer
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/package_runtime_consumer
  INSTALLS
  ARGS -Drequired_version=${PROJECT_VERSION} -Drun_discovery_matrix=ON)

if(PROJECT_VERSION_MAJOR EQUAL 0 AND PROJECT_VERSION_MINOR GREATER 0)
  math(EXPR PREVIOUS_MINOR "${PROJECT_VERSION_MINOR} - 1")
  set(PREVIOUS_MINOR_VERSION
    "${PROJECT_VERSION_MAJOR}.${PREVIOUS_MINOR}.${PROJECT_VERSION_PATCH}")

  treefall_add_package_test(cmake_package_rejects_previous_minor
    SCRIPT run_find_package.cmake
    STEM package_runtime_consumer_rejection
    SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/package_runtime_consumer
    INSTALLS KEEP_WITH_ASIO
    ARGS -Drequired_version=${PREVIOUS_MINOR_VERSION} -Dexpect_configure_failure=ON)
  treefall_add_package_test(cmake_treefall_package_rejects_previous_minor
    SCRIPT run_find_package.cmake
    STEM package_runtime_consumer_rejection_treefall
    SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/package_runtime_consumer
    INSTALLS KEEP_WITH_ASIO
    ARGS -Drequired_version=${PREVIOUS_MINOR_VERSION}
         -Dpackage_name=TreefallSDK
         -Dexpect_configure_failure=ON)
endif()

treefall_add_package_test(cmake_audio_io_retired_enum_rejection
  SCRIPT run_expected_compile_failure.cmake
  STEM retired_enum_rejection
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/cmake/retired_enum_rejection
  INSTALLS
  ARGS -DEXPECTED_DIAGNOSTIC_SYMBOL=AudioDriverRuntimeOutcome
       -DEXPECTED_FAILURE_TARGET=retired_enum_consumer
       -DPOSITIVE_TARGET=public_audio_io_consumer)

treefall_add_package_test(cmake_audio_io_retired_telemetry_field_rejection
  SCRIPT run_expected_compile_failure.cmake
  STEM retired_telemetry_field_rejection
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/cmake/retired_telemetry_field_rejection
  INSTALLS
  ARGS -DEXPECTED_DIAGNOSTIC_SYMBOL=runtime_outcome
       -DEXPECTED_FAILURE_TARGET=retired_telemetry_field_consumer
       -DPOSITIVE_TARGET=public_audio_io_consumer)

treefall_add_package_test(cmake_private_session_header_rejection
  SCRIPT run_expected_compile_failure.cmake
  STEM private_session_header_rejection
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/cmake/private_header_rejection
  INSTALLS
  ARGS -DEXPECTED_DIAGNOSTIC_SYMBOL=json_io.h
       -DEXPECTED_FAILURE_TARGET=private_session_header_consumer
       -DPOSITIVE_TARGET=public_session_io_consumer)

treefall_add_package_test(cmake_time_point_constexpr_rejection
  SCRIPT run_expected_compile_failure.cmake
  STEM time_point_constexpr_rejection
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/cmake/time_point_constexpr_rejection
  INSTALLS
  ARGS -DEXPECTED_DIAGNOSTIC_SYMBOL=InvalidTimePointConstantExpression
       -DEXPECTED_FAILURE_TARGET=invalid_time_point_consumer
       -DPOSITIVE_TARGET=public_time_point_consumer)

# ORP127 T10: submodule (add_subdirectory) external-consumer smoke test. Covers
# the co-development consumption path (FourTrack's choice) whose failure mode
# differs from find_package — missing add_subdirectory target/alias visibility
# rather than missing install()/export rules.
treefall_add_package_test(cmake_add_subdirectory
  SCRIPT run_add_subdirectory.cmake
  STEM add_subdirectory
  SOURCE_DIR ${CMAKE_SOURCE_DIR}/tests/cmake/add_subdirectory
  ARGS -Dbuild_type=$<CONFIG>
       -Dsdk_source_dir=${CMAKE_SOURCE_DIR}
       -Drun_discovery_matrix=ON)

add_executable(orpheus_abi_link
  abi_link/main.cpp
)

target_compile_definitions(orpheus_abi_link
  PRIVATE
    ORPHEUS_ABI_LINK_DIR="$<TARGET_FILE_DIR:orpheus_session>"
    ORPHEUS_SESSION_LIB="$<TARGET_FILE_NAME:orpheus_session>"
    ORPHEUS_CLIPGRID_LIB="$<TARGET_FILE_NAME:orpheus_clipgrid>"
    ORPHEUS_RENDER_LIB="$<TARGET_FILE_NAME:orpheus_render>"
    ORP_BUILD_SHARED_CORE=$<BOOL:${ORP_BUILD_SHARED_CORE}>
  )

add_dependencies(orpheus_abi_link orpheus_session orpheus_clipgrid orpheus_render)

target_link_libraries(orpheus_abi_link
  PRIVATE
    ${CMAKE_DL_LIBS}
)

target_include_directories(orpheus_abi_link
  PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)

orpheus_enable_warnings(orpheus_abi_link)

add_test(NAME abi_link COMMAND orpheus_abi_link)

if(NOT ORP_BUILD_SHARED_CORE)
  set_tests_properties(abi_link PROPERTIES DISABLED ON)
endif()
set_tests_properties(abi_link PROPERTIES LABELS "extended;package")

# On Linux with GCC + ASan, dlopen-ing sanitized shared libraries from the
# (unsanitized) abi_link host aborts with "ASan runtime does not come first in
# initial library list" unless the runtime is preloaded. Mirror of the macOS
# DYLD_INSERT_LIBRARIES block below.
if(UNIX
   AND NOT APPLE
   AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND CMAKE_BUILD_TYPE MATCHES "Debug"
   AND ORP_ENABLE_ASAN)
  execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libasan.so
    OUTPUT_VARIABLE ASAN_SO_PATH
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
  if(EXISTS "${ASAN_SO_PATH}")
    set_tests_properties(abi_link PROPERTIES
      ENVIRONMENT "LD_PRELOAD=${ASAN_SO_PATH}"
    )
  endif()
endif()

# On macOS with ASan + dlopen, interceptors fail unless the ASan dylib is
# preloaded via DYLD_INSERT_LIBRARIES. Detect the runtime path from the
# compiler and set it for the abi_link test (which uses dlopen internally).
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_BUILD_TYPE MATCHES "Debug")
  execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libclang_rt.asan_osx_dynamic.dylib
    OUTPUT_VARIABLE ASAN_DYLIB_PATH
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
  if(EXISTS "${ASAN_DYLIB_PATH}")
    set_tests_properties(abi_link PROPERTIES
      ENVIRONMENT "DYLD_INSERT_LIBRARIES=${ASAN_DYLIB_PATH}"
    )
  endif()
endif()

orpheus_stage_runtime_dlls_in_directory()

endif()