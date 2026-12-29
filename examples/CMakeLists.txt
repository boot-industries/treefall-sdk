# SPDX-License-Identifier: MIT
# examples/CMakeLists.txt
#
# Treefall SDK Example Applications

# treefall_add_example(<name> <sources>...)
# Builds one example executable against the Treefall compatibility targets (aliases of the
# canonical Orpheus targets in both source and installed-package builds), with the
# platform audio driver, warnings and an install rule into bin.
function(treefall_add_example name)
  add_executable(${name} ${ARGN})
  target_compile_features(${name} PRIVATE cxx_std_20)
  target_link_libraries(${name} PRIVATE
    Treefall::transport
    Treefall::audio_io
  )

  # Platform-specific audio drivers
  if(TARGET Treefall::audio_driver_coreaudio)
    target_link_libraries(${name} PRIVATE Treefall::audio_driver_coreaudio)
    target_compile_definitions(${name} PRIVATE ORPHEUS_ENABLE_COREAUDIO)
  elseif(WIN32 AND TARGET Treefall::audio_driver_wasapi)
    target_link_libraries(${name} PRIVATE Treefall::audio_driver_wasapi)
  endif()

  # Compiler warnings
  if(MSVC)
    target_compile_options(${name} PRIVATE /W4)
  else()
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()

  install(TARGETS ${name} DESTINATION bin)
endfunction()

# Examples subdirectories
add_subdirectory(simple_player)
add_subdirectory(multi_clip_trigger)
