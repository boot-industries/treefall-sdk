# SPDX-License-Identifier: MIT

# Platform Audio Drivers
#
# Provides platform-specific audio I/O implementations:
# - CoreAudio (macOS)
# - WASAPI (Windows)
# - ASIO (Windows, optional)
# - Dummy (all platforms, for testing)

# Build options
option(ORPHEUS_ENABLE_COREAUDIO "Build CoreAudio driver (macOS)" ${APPLE})
option(ORPHEUS_ENABLE_WASAPI "Build WASAPI driver (Windows)" ${WIN32})
option(ORPHEUS_ENABLE_ASIO "Build ASIO driver (Windows, requires ASIO SDK)" OFF)

if(ORPHEUS_ENABLE_COREAUDIO AND NOT APPLE)
    message(FATAL_ERROR "ORPHEUS_ENABLE_COREAUDIO requires an Apple platform")
endif()
if(ORPHEUS_ENABLE_WASAPI AND NOT WIN32)
    message(FATAL_ERROR "ORPHEUS_ENABLE_WASAPI requires Windows")
endif()
if(ORPHEUS_ENABLE_ASIO AND NOT WIN32)
    message(FATAL_ERROR "ORPHEUS_ENABLE_ASIO requires Windows")
endif()

# Note: Dummy driver is built in core/audio_io alongside audio file reader

# Audio Driver Manager (platform-agnostic device enumeration and management)
add_library(orpheus_audio_driver_manager STATIC
    driver_manager.cpp
    coreaudio/coreaudio_endpoint_catalog.cpp
    wasapi/wasapi_endpoint_catalog.cpp
)

target_include_directories(orpheus_audio_driver_manager
    PUBLIC
        $<BUILD_INTERFACE:${ORPHEUS_ROOT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${ORPHEUS_ROOT_SOURCE_DIR}/src/core
)

target_link_libraries(orpheus_audio_driver_manager
    PUBLIC
        orpheus_session  # For SessionGraphError
        orpheus_audio_io  # For the cross-platform dummy driver factory
)

# Link platform-specific frameworks
if(APPLE AND ORPHEUS_ENABLE_COREAUDIO)
    target_link_libraries(orpheus_audio_driver_manager
        PUBLIC
            "-framework CoreAudio"
            "-framework CoreFoundation"
    )
endif()

target_compile_features(orpheus_audio_driver_manager PUBLIC cxx_std_20)
set_target_properties(orpheus_audio_driver_manager PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(APPLE AND ORPHEUS_ENABLE_COREAUDIO)
    target_compile_definitions(orpheus_audio_driver_manager
        PRIVATE ORPHEUS_ENABLE_COREAUDIO)
endif()
if(WIN32 AND ORPHEUS_ENABLE_WASAPI)
    target_compile_definitions(orpheus_audio_driver_manager
        PRIVATE ORPHEUS_ENABLE_WASAPI)
endif()

add_library(Orpheus::audio_driver_manager ALIAS orpheus_audio_driver_manager)
add_library(Orpheus::orpheus_audio_driver_manager ALIAS orpheus_audio_driver_manager)

orpheus_enable_warnings(orpheus_audio_driver_manager)
orpheus_enable_sanitizers(orpheus_audio_driver_manager)

message(STATUS "Treefall SDK: Audio Driver Manager enabled")

# CoreAudio driver (macOS)
if(APPLE AND ORPHEUS_ENABLE_COREAUDIO)
    add_library(orpheus_audio_driver_coreaudio STATIC
        coreaudio/coreaudio_driver.cpp
        coreaudio/coreaudio_property_api.cpp
        coreaudio/coreaudio_sample_rate_transaction.cpp
        coreaudio/coreaudio_route_resolver.cpp
        coreaudio/coreaudio_endpoint_monitor.cpp
        coreaudio/coreaudio_route_monitor.cpp
        coreaudio/coreaudio_teardown.cpp

    )

    target_include_directories(orpheus_audio_driver_coreaudio
        PUBLIC
            $<BUILD_INTERFACE:${ORPHEUS_ROOT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${ORPHEUS_ROOT_SOURCE_DIR}/src/core
    )

    target_link_libraries(orpheus_audio_driver_coreaudio
        PUBLIC
            orpheus_session  # For SessionGraphError
            orpheus_audio_utils  # For directional sample-rate conversion
            "-framework CoreAudio"
            "-framework AudioToolbox"
            "-framework CoreFoundation"
    )

    target_compile_features(orpheus_audio_driver_coreaudio PUBLIC cxx_std_20)
    set_target_properties(orpheus_audio_driver_coreaudio PROPERTIES POSITION_INDEPENDENT_CODE ON)

    target_compile_definitions(orpheus_audio_driver_coreaudio
        PUBLIC
            ORPHEUS_ENABLE_COREAUDIO
    )
    if(ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
        target_compile_definitions(orpheus_audio_driver_coreaudio
            PRIVATE ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
    endif()

    orpheus_enable_warnings(orpheus_audio_driver_coreaudio)
    orpheus_enable_sanitizers(orpheus_audio_driver_coreaudio)

    message(STATUS "Treefall SDK: CoreAudio driver enabled")
    target_link_libraries(orpheus_audio_driver_manager
        PUBLIC
            orpheus_audio_driver_coreaudio
    )

endif()


# WASAPI driver (Windows)
if(WIN32 AND ORPHEUS_ENABLE_WASAPI)
    add_library(orpheus_audio_driver_wasapi STATIC
        wasapi/wasapi_driver.cpp
        wasapi/wasapi_driver.h
        wasapi/wasapi_device_format.h
        wasapi/wasapi_endpoint_monitor.cpp
        wasapi/wasapi_endpoint_monitor.h
        wasapi/wasapi_endpoint_notifier.cpp
        wasapi/wasapi_endpoint_notifier.h
        wasapi/wasapi_owner_thread.h
        wasapi/wasapi_text.h
    )

    target_include_directories(orpheus_audio_driver_wasapi
        PUBLIC
            $<BUILD_INTERFACE:${ORPHEUS_ROOT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${ORPHEUS_ROOT_SOURCE_DIR}/src/core
            ${ORPHEUS_ROOT_SOURCE_DIR}/src/platform/audio_drivers/wasapi
    )

    target_link_libraries(orpheus_audio_driver_wasapi
        PUBLIC
            orpheus_session  # For SessionGraphError
            Ole32
            Avrt
    )

    target_compile_features(orpheus_audio_driver_wasapi PUBLIC cxx_std_20)
    set_target_properties(orpheus_audio_driver_wasapi PROPERTIES POSITION_INDEPENDENT_CODE ON)

    target_compile_definitions(orpheus_audio_driver_wasapi
        PUBLIC
            ORPHEUS_ENABLE_WASAPI
    )
    if(ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
        target_compile_definitions(orpheus_audio_driver_wasapi
            PRIVATE ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
    endif()

    orpheus_enable_warnings(orpheus_audio_driver_wasapi)
    orpheus_enable_sanitizers(orpheus_audio_driver_wasapi)

    message(STATUS "Treefall SDK: WASAPI driver enabled")
    target_link_libraries(orpheus_audio_driver_manager
        PUBLIC orpheus_audio_driver_wasapi)
endif()

# ASIO driver (Windows, optional, source-only)
#
# Needs Steinberg's ASIO SDK, supplied separately (it is dual-licensed and is
# never copied into this repository). Only its headers under common/ are used.
# The target is excluded from install, export and the package manifest, so the
# manager links it through BUILD_LOCAL_INTERFACE (CMake 3.26) and stays
# exportable.
if(WIN32 AND ORPHEUS_ENABLE_ASIO)
    if(CMAKE_VERSION VERSION_LESS 3.26)
        message(FATAL_ERROR
            "ORPHEUS_ENABLE_ASIO=ON needs CMake 3.26 or newer (BUILD_LOCAL_INTERFACE keeps "
            "the source-only ASIO target out of the exported package).")
    endif()
    if(NOT DEFINED ASIO_SDK_PATH OR "${ASIO_SDK_PATH}" STREQUAL "")
        message(FATAL_ERROR
            "ORPHEUS_ENABLE_ASIO=ON requires the Steinberg ASIO SDK: set "
            "TREEFALL_ASIO_SDK_PATH (or ASIO_SDK_PATH) to the SDK directory that "
            "contains common/iasiodrv.h.")
    endif()
    if(NOT EXISTS "${ASIO_SDK_PATH}/common/iasiodrv.h")
        message(FATAL_ERROR
            "ASIO_SDK_PATH=${ASIO_SDK_PATH} does not contain common/iasiodrv.h; point it "
            "at the extracted Steinberg ASIO SDK directory.")
    endif()

    add_library(orpheus_audio_driver_asio STATIC
        asio/asio_apartment.cpp
        asio/asio_apartment.h
        asio/asio_catalog.cpp
        asio/asio_catalog.h
        asio/asio_driver.cpp
        asio/asio_driver.h
        asio/asio_system_backend.cpp
    )

    target_include_directories(orpheus_audio_driver_asio
        PUBLIC
            $<BUILD_INTERFACE:${ORPHEUS_ROOT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${ORPHEUS_ROOT_SOURCE_DIR}/src/core
    )
    # Vendor headers: build-tree only, and SYSTEM so their warnings stay theirs.
    target_include_directories(orpheus_audio_driver_asio SYSTEM
        PUBLIC
            $<BUILD_INTERFACE:${ASIO_SDK_PATH}/common>
    )

    target_link_libraries(orpheus_audio_driver_asio
        PUBLIC
            orpheus_session  # For SessionGraphError
            Ole32
            Advapi32
            User32
    )

    target_compile_features(orpheus_audio_driver_asio PUBLIC cxx_std_20)
    set_target_properties(orpheus_audio_driver_asio PROPERTIES POSITION_INDEPENDENT_CODE ON)

    target_compile_definitions(orpheus_audio_driver_asio
        PUBLIC
            ORPHEUS_ENABLE_ASIO
    )

    orpheus_enable_warnings(orpheus_audio_driver_asio)
    orpheus_enable_sanitizers(orpheus_audio_driver_asio)

    message(STATUS "Treefall SDK: ASIO driver enabled (SDK path: ${ASIO_SDK_PATH})")
    target_link_libraries(orpheus_audio_driver_manager
        PUBLIC $<BUILD_LOCAL_INTERFACE:orpheus_audio_driver_asio>)
endif()

# Aggregate library (links all enabled drivers)
add_library(orpheus_audio_drivers INTERFACE)

target_link_libraries(orpheus_audio_drivers
    INTERFACE
        orpheus_audio_driver_manager
        $<$<BOOL:${ORPHEUS_ENABLE_COREAUDIO}>:orpheus_audio_driver_coreaudio>
        $<$<BOOL:${ORPHEUS_ENABLE_WASAPI}>:orpheus_audio_driver_wasapi>
        $<$<BOOL:${ORPHEUS_ENABLE_ASIO}>:orpheus_audio_driver_asio>
)
