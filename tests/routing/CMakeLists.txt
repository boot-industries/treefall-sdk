# SPDX-License-Identifier: MIT

# Gain smoother unit tests
orpheus_add_gtest(gain_smoother_test
    LIBS orpheus_routing
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# Routing matrix unit tests
orpheus_add_gtest(routing_matrix_test
    LIBS orpheus_routing
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# True-peak readings of known signals
orpheus_add_gtest(true_peak_meter_test
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

if(TARGET Orpheus::diagnostics)
    orpheus_add_gtest(loudness_meter_test
        LIBS Orpheus::diagnostics
        RT_GUARD)
endif()

# Graph-neutral routing seam + soundboard facade
orpheus_add_gtest(audio_graph_test
    LIBS orpheus_routing orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

orpheus_stage_runtime_dlls_in_directory()
