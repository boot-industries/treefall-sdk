# SPDX-License-Identifier: MIT

# Polyphase resampler unit test. Standalone — links only
# orpheus_audio_utils (no libsndfile, no JUCE, host-neutral).
orpheus_add_gtest(polyphase_resampler_test
    SOURCES polyphase_resampler_test.cpp directional_sample_rate_converter_test.cpp
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

# Resampling seek test: ResamplingAudioFileReader is part of every build.
target_sources(polyphase_resampler_test PRIVATE resampling_seek_test.cpp)
target_include_directories(polyphase_resampler_test
    PRIVATE ${CMAKE_SOURCE_DIR}/src/core/audio_io)

orpheus_add_gtest(realtime_borrowed_target_test
    INCLUDES ${CMAKE_SOURCE_DIR}/src/core
    LABELS "fast;unit")

# Sample-accurate, bounded trigger voice contract and RT allocation gate.
orpheus_add_gtest(trigger_voice_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include
    RT_GUARD)

# Scrub resampler unit test. Standalone — links only
# orpheus_audio_utils (no libsndfile, no JUCE, host-neutral).
orpheus_add_gtest(scrub_resampler_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

# Prepared/offline Master tape-varispeed contract.
orpheus_add_gtest(tape_varispeed_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

# Lock-free input ring + capture-stream contract. Links audio_io
# so the capture->disk pairing test can use the reader/writer when available.
orpheus_add_gtest(audio_input_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

# Analysis facade (standalone; links audio_utils only)
orpheus_add_gtest(audio_analysis_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/tests)

orpheus_add_gtest(media_integrity_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

# Backward/windowed read (readSamplesEndingAt). The base-default
# half (in-memory fake reader) is host-neutral; the decoding-reader half reads a
# temporary WAV through the in-SDK decoders.
orpheus_add_gtest(reverse_read_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# Allocation-free capability registry and truthful codec/file preflight.
orpheus_add_gtest(audio_file_capabilities_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(audio_file_capabilities_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")

# Reader tests (the in-SDK decoders serve every build).
orpheus_add_gtest(audio_file_reader_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)
target_compile_definitions(audio_file_reader_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")

# Waveform processor tests
orpheus_add_gtest(waveform_processor_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# IAudioFileWriter tests. The writer is SDK-owned, so this runs on
# every build; only the reader-backed round-trip tests skip when no reader exists.
orpheus_add_gtest(audio_file_writer_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
             ${CMAKE_SOURCE_DIR}/tests)

# Lossless reader (WAV, AIFF, FLAC): sample values, metadata, malformed edges, refusals, seek.
orpheus_add_gtest(audio_file_lossless_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)
target_compile_definitions(audio_file_lossless_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_file_lossless_test)

# readSamples of the in-SDK decoders allocates nothing after open.
orpheus_add_gtest(audio_file_realtime_read_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
    RT_GUARD)
target_compile_definitions(audio_file_realtime_read_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_file_realtime_read_test)

# Unicode and over-260-character paths. Decoder families add their sources to the test.
orpheus_add_gtest(audio_file_path_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)
target_compile_definitions(audio_file_path_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_file_path_test)

# Differential test against libsndfile: a developer check, never built by default or in CI.
if(ORPHEUS_LIBSNDFILE_PARITY_TEST)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PARITY_SNDFILE REQUIRED IMPORTED_TARGET sndfile)
    orpheus_add_gtest(audio_file_parity_test
        LIBS orpheus_audio_io orpheus_session PkgConfig::PARITY_SNDFILE
        INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)
    target_compile_definitions(audio_file_parity_test PRIVATE
        ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
endif()

# A format added through the internal decoder seam reaches every reader
# consumer (front end, probe, resampler, waveform, prepared and streaming
# sources) with no format-specific code.
orpheus_add_gtest(audio_decoder_seam_test
    LIBS orpheus_transport orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
    LABELS "fast;unit")

# AAC-LC in MP4/M4A: the first-party demuxer, gapless and seek arithmetic with a fake
# packet decoder (every platform), and the operating-system decoder against the corpus.
orpheus_add_gtest(audio_file_aac_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core ${CMAKE_SOURCE_DIR}/tests
    LABELS "fast;unit")
target_compile_definitions(audio_file_aac_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_file_aac_test)

# MP3 decode: exact length and alignment, bit-identical seek, refusals, malformed inputs and the
# allocation-free read path, over the committed corpus.
orpheus_add_gtest(audio_file_mp3_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core ${CMAKE_SOURCE_DIR}/tests
    LABELS "unit"
    RT_GUARD)
target_compile_definitions(audio_file_mp3_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_file_mp3_test)

# Dummy driver tests
orpheus_add_gtest(dummy_driver_test
    LIBS orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# Deterministic, non-mutating CoreAudio route compatibility probe.
if(APPLE AND ORPHEUS_ENABLE_COREAUDIO)
    orpheus_add_gtest(coreaudio_route_probe_test
        LIBS orpheus_audio_driver_coreaudio orpheus_session "-framework CoreFoundation"
        INCLUDES ${CMAKE_SOURCE_DIR}/src/core
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers
        LABELS "unit")

    # Hardware-free route-monitor and sample-rate-transaction contracts run
    # against the injected property fake, so they belong in the fast loop.
    orpheus_add_gtest(coreaudio_route_unit_test
        SOURCES coreaudio_route_monitor_test.cpp coreaudio_sample_rate_transaction_test.cpp
        LIBS orpheus_audio_driver_coreaudio orpheus_session "-framework CoreFoundation"
        INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers
        LABELS "fast;unit")

    # The production driver end to end on injected devices and synthetic units:
    # rates above 48 kHz, wide conversion, a separate device rate, and native
    # stops that take seconds.
    orpheus_add_gtest(coreaudio_rate_and_teardown_test
        LIBS orpheus_audio_driver_coreaudio orpheus_transport orpheus_audio_io orpheus_session
             "-framework CoreFoundation"
        INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers
        LABELS "unit"
        RT_GUARD)
endif()

# CoreAudio driver tests (macOS only)
if(ORPHEUS_ENABLE_COREAUDIO AND ORPHEUS_ENABLE_EXTENDED_TESTS)
    orpheus_add_gtest(coreaudio_driver_test
        SOURCES coreaudio_driver_test.cpp coreaudio_output_only_injected_test.cpp
        LIBS orpheus_audio_driver_coreaudio orpheus_session "-framework CoreFoundation"
        INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers
        LABELS "extended;hardware")
endif()

# Shared-mode format decision (rate conversion flags, endpoint channel count,
# low-latency engine period). Host-neutral, so the decision the Windows runtime
# applies is verified on every platform.
orpheus_add_gtest(wasapi_format_negotiation_test
    INCLUDES ${CMAKE_SOURCE_DIR}/include)

# The thread the Windows driver acquires and releases its stream services on.
# Host-neutral, so its ordering is verified on every platform and under TSan.
find_package(Threads REQUIRED)
orpheus_add_gtest(wasapi_owner_thread_test
    LIBS Threads::Threads)

# Device wake records and stream state of an output backend. Host-neutral, so the
# arithmetic and the cross-thread reads are verified on every platform and under TSan.
orpheus_add_gtest(device_service_log_test
    LIBS Threads::Threads
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)
orpheus_enable_warnings(device_service_log_test)

if(WIN32 AND ORPHEUS_ENABLE_WASAPI)
    orpheus_add_gtest(wasapi_driver_test
        SOURCES wasapi_driver_test.cpp
                wasapi_endpoint_notifier_test.cpp
                wasapi_endpoint_monitor_test.cpp
                wasapi_manager_endpoint_test.cpp
        LIBS orpheus_audio_driver_wasapi orpheus_audio_driver_manager
        INCLUDES ${CMAKE_SOURCE_DIR}/include
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers/wasapi
        LABELS "extended;hardware")
endif()

# ASIO backend (Windows, optional, source-only). Fake IASIO drivers only: no
# real-device evidence, and the target needs the separately supplied vendor SDK.
if(WIN32 AND ORPHEUS_ENABLE_ASIO)
    orpheus_add_gtest(asio_driver_test
        LIBS orpheus_audio_driver_asio orpheus_audio_driver_manager orpheus_test_rt_guard
        INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
                 ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers/asio
        LABELS "extended")
endif()

# Audio Driver Manager tests (orpheus_audio_io supplies the dummy driver)
orpheus_add_gtest(driver_manager_test
    SOURCES driver_manager_test.cpp
            coreaudio_endpoint_monitor_test.cpp
            coreaudio_endpoint_catalog_test.cpp
            wasapi_endpoint_catalog_test.cpp
            wasapi_endpoint_facts_test.cpp
    LIBS orpheus_audio_driver_manager orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core
             ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers)

# If CoreAudio is enabled, link it for hot-swap tests
if(ORPHEUS_ENABLE_COREAUDIO)
    target_link_libraries(driver_manager_test PRIVATE
        orpheus_audio_driver_coreaudio
        "-framework CoreFoundation"
    )
endif()

# Endpoint-monitor worker shared by the CoreAudio and WASAPI monitors.
# Host-neutral, so the worker the Windows runtime uses is verified everywhere.
orpheus_add_gtest(endpoint_monitor_core_test
    LIBS Threads::Threads
    INCLUDES ${CMAKE_SOURCE_DIR}/src/platform/audio_drivers)

# Device hot-swap integration tests (orpheus_audio_io supplies the dummy driver)
orpheus_add_gtest(device_hot_swap_test
    LIBS orpheus_audio_driver_manager orpheus_audio_io orpheus_session
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/core)

# If CoreAudio is enabled, link it for hot-swap tests
if(ORPHEUS_ENABLE_COREAUDIO)
    target_link_libraries(device_hot_swap_test PRIVATE
        orpheus_audio_driver_coreaudio
        "-framework CoreFoundation"
    )
endif()

# Test-support helpers (WAV/AIFF writers, signal generators, analysis helpers, fixture loader).
# Header-only, so the test links nothing.
orpheus_add_gtest(audio_test_support_test
    INCLUDES ${CMAKE_SOURCE_DIR}/tests
    LABELS "fast;unit")
target_compile_definitions(audio_test_support_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_test_support_test)

# The committed audio corpus (tests/fixtures/audio: base64 text plus MANIFEST.json): every entry
# must decode to its recorded SHA-256.
orpheus_add_gtest(audio_fixture_manifest_test
    LIBS orpheus_audio_utils
    INCLUDES ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/tests
    LABELS "fast;unit")
target_compile_definitions(audio_fixture_manifest_test PRIVATE
    ORPHEUS_AUDIO_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/audio")
orpheus_enable_warnings(audio_fixture_manifest_test)

# Developer tool, never run by ctest: writes the source WAVs the committed fixtures were encoded
# from. tools/make_audio_fixtures.py builds and runs it.
add_executable(make_audio_fixture_sources make_audio_fixture_sources.cpp)
orpheus_enable_warnings(make_audio_fixture_sources)

orpheus_stage_runtime_dlls_in_directory()
