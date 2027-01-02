# SPDX-License-Identifier: MIT

set(_transport_libs orpheus_transport orpheus_audio_io orpheus_session)
set(_transport_includes ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# Unit tests
orpheus_add_gtest(transport_controller_test
    LIBS ${_transport_libs}
    INCLUDES ${_transport_includes})

orpheus_add_gtest(clip_dsp_test
    LIBS orpheus_transport
    RT_GUARD)

orpheus_add_gtest(parametric_eq_test
    LIBS orpheus_transport
    INCLUDES ${CMAKE_SOURCE_DIR}/src/core
    RT_GUARD)

# Bounded multi-producer command-ingress regressions.
orpheus_add_gtest(command_ingress_test
    LIBS ${_transport_libs}
    INCLUDES ${_transport_includes}
    LABELS "fast;unit"
    OWN_MAIN)

# Fade processing tests
orpheus_add_gtest(fade_processing_test
    LIBS ${_transport_libs}
    INCLUDES ${_transport_includes})

# OUT point enforcement tests
orpheus_add_gtest(out_point_enforcement_test
    LIBS ${_transport_libs}
    INCLUDES ${_transport_includes})

# An MP3 clip renders identically through the prepared and the streaming source, at
# every block size.
orpheus_add_gtest(streaming_lossy_test
    LIBS ${_transport_libs}
    INCLUDES ${_transport_includes} ${CMAKE_SOURCE_DIR}/tests
    LABELS "unit")
target_compile_definitions(streaming_lossy_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")

# Integration tests (requires orpheus_audio_io)
if(TARGET orpheus_audio_io)

    orpheus_add_gtest(transport_integration_test
        SOURCES integration_test.cpp
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    orpheus_add_gtest(multichannel_transport_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    if(ORPHEUS_ENABLE_EXTENDED_TESTS)
    # Multi-clip stress test
    orpheus_add_gtest(multi_clip_stress_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        LABELS "extended;stress")
    endif()

    # File work on one clip never delays a call on another; ticketed off-thread preparation.
    orpheus_add_gtest(clip_registration_isolation_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # A read that does not return delays only its own streaming clip.
    orpheus_add_gtest(stream_worker_isolation_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Per-clip level readings in the realtime telemetry snapshot.
    orpheus_add_gtest(clip_level_telemetry_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Clip gain tests
    orpheus_add_gtest(clip_gain_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Per-clip audio-control contract tests
    orpheus_add_gtest(clip_controls_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        RT_GUARD)

    # Clip loop tests
    orpheus_add_gtest(clip_loop_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Clip metadata tests
    orpheus_add_gtest(clip_metadata_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Clip restart tests
    orpheus_add_gtest(clip_restart_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Clip seek tests
    orpheus_add_gtest(clip_seek_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Clip cue points tests
    orpheus_add_gtest(clip_cue_points_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes} ${CMAKE_SOURCE_DIR}/tests)

    if(ORPHEUS_ENABLE_EXTENDED_TESTS)
    # Callback queue stress tests
    orpheus_add_gtest(callback_queue_stress_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        LABELS "extended;stress"
        RT_GUARD)
    endif()

    # Public callback-loss telemetry and coherent reconciliation snapshot.
    orpheus_add_gtest(callback_loss_telemetry_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    if(ORPHEUS_ENABLE_EXTENDED_TESTS)
    # ThreadSanitizer stress harness for per-voice state.
    # Builds/runs under normal Debug too (liveness check); TSan is the verdict.
    orpheus_add_gtest(voice_state_tsan_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        LABELS "extended;stress"
        RT_GUARD)
    endif()

    # Per-sample stop fade envelope measurement
    orpheus_add_gtest(stop_fade_envelope_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Click-free voice pause and resume
    orpheus_add_gtest(clip_pause_resume_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        RT_GUARD)

    # Sample-accurate scheduled clip starts: startClipAfter, startClipAt, cancel
    orpheus_add_gtest(scheduled_start_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        RT_GUARD)

    # Scheduled crossfade transition (scheduleTransition)
    orpheus_add_gtest(scheduled_transition_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        RT_GUARD)

    # Live output channel count change
    orpheus_add_gtest(transport_output_width_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        RT_GUARD)

    # Clip gain smoothing (anti-zipper) measurement
    orpheus_add_gtest(clip_gain_smoothing_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Voice mode API
    orpheus_add_gtest(voice_mode_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Choke primitive + configurable voice caps
    orpheus_add_gtest(choke_and_voice_cap_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # One-command atomic metadata-group start/choke admission.
    orpheus_add_gtest(atomic_group_choke_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})

    # Host-facing transport API - getRoutingMatrix / panic / unregisterClipAudio,
    # plus the fade-overlap re-fire independent-cursor regression.
    orpheus_add_gtest(host_transport_api_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes}
        RT_GUARD)

    if(ORPHEUS_ENABLE_EXTENDED_TESTS)
    # Runtime realtime-safety harness (alloc hooks + /proc/self/io).
    # Proves at runtime whether the audio thread allocates or
    # performs file I/O — not just that forbidden tokens are absent statically.
    orpheus_add_gtest(realtime_harness_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes} ${CMAKE_SOURCE_DIR}/tests
        LABELS "extended;stress"
        OWN_MAIN
        RT_GUARD)

    # The registered render-path deadline measurement. The
    # observation count is reduced so the gate fits CI's budget; the full
    # 10,000-observation qualification stays available by setting
    # ORPHEUS_DEADLINE_OBSERVATIONS when running the binary directly.
    #
    # The p99 budget has one source, budgets.json. The harness clamps any
    # configured ratio to a 0.5 ceiling, so a budget above it is rejected here
    # instead of being silently lowered at run time.
    file(READ "${PROJECT_SOURCE_DIR}/budgets.json" _orp_budgets)
    string(JSON _orp_p99 GET "${_orp_budgets}" budgets renderBlockTime p99FractionOfDeadline)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/budgets.json")
    if(_orp_p99 GREATER 0.5)
        message(FATAL_ERROR "budgets.json p99FractionOfDeadline (${_orp_p99}) exceeds the harness ceiling 0.5")
    endif()
    # The performance validator (tools/validate_performance.py) finds gates by
    # scanning for a literal add_test(NAME ...), so this one is not wrapped.
    add_test(
        NAME realtime_render_deadline_distribution
        COMMAND realtime_harness_test --gtest_filter=RealtimeHarnessTest.WorstCaseTopologyDeadlineDistribution
    )
    # GTEST_SKIP exits 0, so a skipped measurement is detected structurally from
    # gtest's own "[  SKIPPED ]" line rather than from message text. CTest then
    # reports it as Skipped, which tools/validate_performance.py treats as a failure.
    set_tests_properties(realtime_render_deadline_distribution PROPERTIES
        LABELS "extended;perf"
        ENVIRONMENT "ORPHEUS_RUN_WORST_CASE_BENCHMARK=1;ORPHEUS_DEADLINE_OBSERVATIONS=500;ORPHEUS_DEADLINE_WARMUPS=20;ORPHEUS_DEADLINE_RATES=48000;ORPHEUS_DEADLINE_P99_RATIO=${_orp_p99}"
        SKIP_REGULAR_EXPRESSION "\\[  SKIPPED \\]"
        TIMEOUT 900)

    # Rendered streaming seek priming and failure-atomic page leases.
    orpheus_add_gtest(streaming_seek_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes} ${CMAKE_SOURCE_DIR}/tests
        LABELS "extended;stress"
        OWN_MAIN
        RT_GUARD)
    endif()

    # Golden render-hash determinism gate (block-size invariance
    # + run-to-run reproducibility). Parity oracle for the streaming sources.
    orpheus_add_gtest(transport_render_hash_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes} ${CMAKE_SOURCE_DIR}/tests
        OWN_MAIN)

    # End-to-end sample-rate conversion in the transport
    orpheus_add_gtest(sample_rate_conversion_test
        LIBS ${_transport_libs}
        INCLUDES ${_transport_includes})
endif()

orpheus_stage_runtime_dlls_in_directory()
