cmake_minimum_required(VERSION 3.24)

if(APPLE)
    add_executable(hedgehogwsi-metal-bench metal_present_bench.mm)
    set_target_properties(hedgehogwsi-metal-bench PROPERTIES
        OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON OBJCXX_EXTENSIONS OFF)
    target_compile_options(hedgehogwsi-metal-bench PRIVATE -fobjc-arc -Wall -Wextra -Wpedantic)
    target_link_libraries(hedgehogwsi-metal-bench PRIVATE HedgehogWSI::hedgehog)
    if(HWSI_BUILD_TESTS)
        enable_testing()
        # End with --help so argument checks never open a window.
        add_test(NAME hedgehogwsi_metal_bench_options COMMAND hedgehogwsi-metal-bench
            --mode async-mailbox --width 640 --height 360 --seconds 0.5 --warmup 0
            --fill-passes 2 --slots 6 --max-drawables 2 --pixel-format rgba16f --help)
        add_test(NAME hedgehogwsi_metal_bench_paced_options COMMAND hedgehogwsi-metal-bench
            --mode direct-vsync-paced --max-drawables 3 --help)
        add_test(NAME hedgehogwsi_metal_bench_short_help COMMAND hedgehogwsi-metal-bench -h)
        set_tests_properties(hedgehogwsi_metal_bench_short_help PROPERTIES
            PASS_REGULAR_EXPRESSION "hedgehogwsi-metal-bench .*options")
        add_test(NAME hedgehogwsi_metal_bench_invalid_duration
            COMMAND hedgehogwsi-metal-bench --seconds nan --help)
        add_test(NAME hedgehogwsi_metal_bench_missing_path
            COMMAND hedgehogwsi-metal-bench --json --help)
        add_test(NAME hedgehogwsi_metal_bench_missing_path_short
            COMMAND hedgehogwsi-metal-bench --json -h --help)
        set_tests_properties(hedgehogwsi_metal_bench_invalid_duration
            hedgehogwsi_metal_bench_missing_path hedgehogwsi_metal_bench_missing_path_short
            PROPERTIES WILL_FAIL TRUE)
    endif()

    option(HWSI_BUILD_VULKAN_BENCH "Also build the Vulkan and SDL3 benchmark" ON)
    if(NOT HWSI_BUILD_VULKAN_BENCH)
        return()
    endif()
endif()

find_package(Vulkan REQUIRED)

option(HWSI_FETCH_SDL3 "Fetch minimal static SDL3 via FetchContent if not installed" OFF)

set(HWSI_SDL3_TARGET "")
find_package(SDL3 QUIET CONFIG)
if(NOT TARGET SDL3::SDL3 AND NOT TARGET SDL3::SDL3-shared AND NOT TARGET SDL3::SDL3-static)
    find_package(SDL3 QUIET)
endif()
if(TARGET SDL3::SDL3)
    set(HWSI_SDL3_TARGET SDL3::SDL3)
elseif(TARGET SDL3::SDL3-shared)
    set(HWSI_SDL3_TARGET SDL3::SDL3-shared)
elseif(TARGET SDL3::SDL3-static)
    set(HWSI_SDL3_TARGET SDL3::SDL3-static)
endif()
if(HWSI_SDL3_TARGET STREQUAL "")
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SDL3_PC QUIET IMPORTED_TARGET sdl3)
        if(SDL3_PC_FOUND)
            set(HWSI_SDL3_TARGET PkgConfig::SDL3_PC)
        endif()
    endif()
endif()
if(HWSI_SDL3_TARGET STREQUAL "")
    if(HWSI_FETCH_SDL3)
        include(FetchContent)
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
        set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
        set(SDL_DIALOG OFF CACHE BOOL "" FORCE)
        set(SDL_GPU OFF CACHE BOOL "" FORCE)
        set(SDL_HAPTIC OFF CACHE BOOL "" FORCE)
        set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
        set(SDL_JOYSTICK OFF CACHE BOOL "" FORCE)
        set(SDL_POWER OFF CACHE BOOL "" FORCE)
        set(SDL_SENSOR OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            hwsi_sdl3
            GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
            GIT_TAG release-3.4.22
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(hwsi_sdl3)
        set(HWSI_SDL3_TARGET SDL3::SDL3-static)
    else()
        message(FATAL_ERROR "SDL3 not found via CMake or pkg-config. Install sdl3 or configure with -DHWSI_FETCH_SDL3=ON")
    endif()
endif()

if(Vulkan_GLSLC_EXECUTABLE AND NOT Vulkan_GLSLC_EXECUTABLE MATCHES "NOTFOUND")
    set(HWSI_GLSLC "${Vulkan_GLSLC_EXECUTABLE}")
else()
    find_program(HWSI_GLSLC NAMES glslc HINTS "$ENV{VULKAN_SDK}/bin" "$ENV{VULKAN_SDK}/Bin")
endif()
if(NOT HWSI_GLSLC)
    message(FATAL_ERROR "glslc is required to compile bench/shaders into SPIR-V headers")
endif()
message(STATUS "hedgehogwsi-bench glslc: ${HWSI_GLSLC}")
message(STATUS "hedgehogwsi-bench SDL3: ${HWSI_SDL3_TARGET}")

set(HWSI_SPV_HEADER_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/hwsi_spv_to_header.cmake")
file(WRITE "${HWSI_SPV_HEADER_SCRIPT}" [=[
if(NOT DEFINED SPV OR NOT DEFINED HDR OR NOT DEFINED SYMBOL)
    message(FATAL_ERROR "SPV, HDR, and SYMBOL are required")
endif()
if(NOT EXISTS "${SPV}")
    message(FATAL_ERROR "Missing SPIR-V ${SPV}")
endif()
file(READ "${SPV}" _hex HEX)
string(LENGTH "${_hex}" _hex_len)
math(EXPR _bytes "${_hex_len} / 2")
if(_bytes EQUAL 0)
    message(FATAL_ERROR "Empty SPIR-V ${SPV}")
endif()
math(EXPR _rem "${_bytes} % 4")
if(NOT _rem EQUAL 0)
    message(FATAL_ERROR "SPIR-V byte size is not a multiple of 4")
endif()
math(EXPR _words "${_bytes} / 4")
set(_body "")
set(_i 0)
while(_i LESS _words)
    math(EXPR _pos "${_i} * 8")
    string(SUBSTRING "${_hex}" "${_pos}" 8 _word_le)
    string(SUBSTRING "${_word_le}" 0 2 _b0)
    string(SUBSTRING "${_word_le}" 2 2 _b1)
    string(SUBSTRING "${_word_le}" 4 2 _b2)
    string(SUBSTRING "${_word_le}" 6 2 _b3)
    string(APPEND _body "    0x${_b3}${_b2}${_b1}${_b0},\n")
    math(EXPR _i "${_i} + 1")
endwhile()
file(WRITE "${HDR}"
"#pragma once\n#include <stdint.h>\nstatic const uint32_t ${SYMBOL}[] = {\n${_body}};\nstatic const uint32_t ${SYMBOL}_count = ${_words}u;\n")
]=])

set(HWSI_VERT_HDR "${CMAKE_CURRENT_BINARY_DIR}/quad_vert_spv.h")
set(HWSI_FRAG_HDR "${CMAKE_CURRENT_BINARY_DIR}/quad_frag_spv.h")
set(HWSI_VERT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/quad.vert")
set(HWSI_FRAG_SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/quad.frag")

add_custom_command(
    OUTPUT "${HWSI_VERT_HDR}"
    COMMAND "${HWSI_GLSLC}" --target-env=vulkan1.1 -fshader-stage=vert
            -o "${CMAKE_CURRENT_BINARY_DIR}/quad_vert.spv" "${HWSI_VERT_SRC}"
    COMMAND "${CMAKE_COMMAND}"
            -DSPV=${CMAKE_CURRENT_BINARY_DIR}/quad_vert.spv
            -DHDR=${HWSI_VERT_HDR}
            -DSYMBOL=quad_vert_spv
            -P "${HWSI_SPV_HEADER_SCRIPT}"
    DEPENDS "${HWSI_VERT_SRC}" "${HWSI_SPV_HEADER_SCRIPT}"
    VERBATIM
)
add_custom_command(
    OUTPUT "${HWSI_FRAG_HDR}"
    COMMAND "${HWSI_GLSLC}" --target-env=vulkan1.1 -fshader-stage=frag
            -o "${CMAKE_CURRENT_BINARY_DIR}/quad_frag.spv" "${HWSI_FRAG_SRC}"
    COMMAND "${CMAKE_COMMAND}"
            -DSPV=${CMAKE_CURRENT_BINARY_DIR}/quad_frag.spv
            -DHDR=${HWSI_FRAG_HDR}
            -DSYMBOL=quad_frag_spv
            -P "${HWSI_SPV_HEADER_SCRIPT}"
    DEPENDS "${HWSI_FRAG_SRC}" "${HWSI_SPV_HEADER_SCRIPT}"
    VERBATIM
)
add_custom_target(hwsi_bench_shaders DEPENDS "${HWSI_VERT_HDR}" "${HWSI_FRAG_HDR}")

add_executable(hedgehogwsi-bench main.cpp)
add_dependencies(hedgehogwsi-bench hwsi_bench_shaders)
set_source_files_properties(main.cpp PROPERTIES OBJECT_DEPENDS "${HWSI_VERT_HDR};${HWSI_FRAG_HDR}")
target_include_directories(hedgehogwsi-bench PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(hedgehogwsi-bench PRIVATE
    HedgehogWSI::hedgehog
    Vulkan::Vulkan
    ${HWSI_SDL3_TARGET}
)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(hedgehogwsi-bench PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(HWSI_BUILD_TESTS)
    enable_testing()
    add_test(
        NAME hedgehogwsi_bench_offscreen
        COMMAND hedgehogwsi-bench --mode offscreen --seconds 0.5 --warmup 0.1
    )
    set_tests_properties(hedgehogwsi_bench_offscreen PROPERTIES
        ENVIRONMENT "SDL_VIDEO_DRIVER=offscreen;SDL_VIDEODRIVER=offscreen;SDL_AUDIO_DRIVER=dummy"
        TIMEOUT 120
    )
endif()
