cmake_minimum_required(VERSION 3.24)
project(HedgehogWSI VERSION 0.5.1 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJC OBJCXX)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HWSI_BUILD_LAYER "Build VK_LAYER_HEDGEHOG_macos_latency Vulkan explicit layer" ON)
option(HWSI_BUILD_BENCH "Build hedgehogwsi-bench standalone Vulkan WSI benchmark" ON)
option(HWSI_BUILD_TESTS "Build HedgehogWSI unit & integration test suite" ON)

if(NOT Vulkan_INCLUDE_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.cache/vulkan-headers/include/vulkan/vulkan.h")
    set(Vulkan_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.cache/vulkan-headers/include" CACHE PATH "Local Vulkan-Headers include directory")
endif()

# ---- Core SDK library: libhedgehog ----
set(HWSI_SDK_SOURCES
    src/pacer/hwsi_pacer.cpp
    src/pacer/hwsi_deadline_wait.cpp
    src/presenter/hwsi_ring_state.cpp
)

if(APPLE)
    list(APPEND HWSI_SDK_SOURCES
        src/presenter/hwsi_presenter_metal.mm
        src/input/hwsi_input_macos.mm
    )
else()
    list(APPEND HWSI_SDK_SOURCES
        src/presenter/hwsi_presenter_stub.cpp
        src/input/hwsi_input_stub.cpp
    )
endif()

add_library(hedgehog STATIC ${HWSI_SDK_SOURCES})
add_library(HedgehogWSI::hedgehog ALIAS hedgehog)
set_target_properties(hedgehog PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_include_directories(hedgehog
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

if(APPLE)
    target_compile_options(hedgehog PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>
    )
    target_link_libraries(hedgehog PUBLIC
        "-framework Foundation"
        "-framework Metal"
        "-framework QuartzCore"
        "-framework AppKit"
        "-framework CoreGraphics"
        "-framework GameController"
    )
else()
    find_package(Threads REQUIRED)
    target_link_libraries(hedgehog PUBLIC Threads::Threads)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(hedgehog PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---- Vulkan Explicit Pacing & Telemetry Layer ----
if(HWSI_BUILD_LAYER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/layer/hwsi_layer.cpp")
    find_package(Vulkan QUIET)
    if(Vulkan_FOUND)
        add_library(VkLayer_hedgehog_macos_latency SHARED
            src/layer/hwsi_layer.cpp
        )
        target_include_directories(VkLayer_hedgehog_macos_latency PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src
        )
        target_link_libraries(VkLayer_hedgehog_macos_latency PRIVATE
            hedgehog
            Vulkan::Headers
        )
        set_target_properties(VkLayer_hedgehog_macos_latency PROPERTIES
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON
        )
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
            target_compile_options(VkLayer_hedgehog_macos_latency PRIVATE -Wall -Wextra)
        endif()
        if(APPLE)
            target_link_options(VkLayer_hedgehog_macos_latency PRIVATE
                "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/src/layer/VkLayer_hedgehog_macos_latency.exports"
            )
        elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
            target_link_options(VkLayer_hedgehog_macos_latency PRIVATE -Wl,--exclude-libs,ALL)
        endif()

        if(APPLE)
            set(HWSI_LAYER_LIB_PATH "./libVkLayer_hedgehog_macos_latency.dylib")
        else()
            set(HWSI_LAYER_LIB_PATH "./libVkLayer_hedgehog_macos_latency.so")
        endif()
        configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/src/layer/VK_LAYER_HEDGEHOG_macos_latency.json.in
            ${CMAKE_CURRENT_BINARY_DIR}/VK_LAYER_HEDGEHOG_macos_latency.json
            @ONLY
        )
    else()
        message(STATUS "Vulkan headers not found; skipping VkLayer_hedgehog_macos_latency")
    endif()
endif()

# ---- Standalone Non-Engine Vulkan WSI Benchmark ----
if(HWSI_BUILD_BENCH AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bench/CMakeLists.txt")
    add_subdirectory(bench)
endif()

# ---- Tests ----
if(HWSI_BUILD_TESTS)
    enable_testing()

    if(UNIX)
        add_test(NAME test_notproton_schema
            COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_notproton_schema.py")
        add_test(NAME test_notproton_installer
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_notproton_installer.sh"
                "${CMAKE_CURRENT_BINARY_DIR}/test-notproton-sandbox")
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pacer.cpp")
        add_executable(test_pacer tests/test_pacer.cpp)
        target_link_libraries(test_pacer PRIVATE hedgehog)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
            target_compile_options(test_pacer PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME test_pacer COMMAND test_pacer)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_presenter_logic.cpp")
        add_executable(test_presenter_logic tests/test_presenter_logic.cpp)
        target_include_directories(test_presenter_logic PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(test_presenter_logic PRIVATE hedgehog)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
            target_compile_options(test_presenter_logic PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME test_presenter_logic COMMAND test_presenter_logic)
    endif()

    if(TARGET VkLayer_hedgehog_macos_latency AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_layer_pacer.cpp")
        add_executable(test_layer_pacer tests/test_layer_pacer.cpp)
        target_include_directories(test_layer_pacer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(test_layer_pacer PRIVATE hedgehog Vulkan::Vulkan)
        add_test(NAME test_layer_pacer COMMAND test_layer_pacer)
    endif()

    if(APPLE)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_metal_presenter_macos.mm")
            add_executable(test_metal_presenter_macos tests/test_metal_presenter_macos.mm)
            target_compile_options(test_metal_presenter_macos PRIVATE -fobjc-arc)
            target_link_libraries(test_metal_presenter_macos PRIVATE hedgehog)
            add_test(NAME test_metal_presenter_macos COMMAND test_metal_presenter_macos)
        endif()

        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_input_macos.mm")
            add_executable(test_input_macos tests/test_input_macos.mm)
            target_compile_options(test_input_macos PRIVATE -fobjc-arc)
            target_link_libraries(test_input_macos PRIVATE hedgehog)
            add_test(NAME test_input_macos COMMAND test_input_macos)
        endif()
    endif()
endif()
