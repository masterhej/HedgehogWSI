cmake_minimum_required(VERSION 3.24)
project(HedgehogWSI VERSION 0.6.1 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJC OBJCXX)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_EXTENSIONS OFF)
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

set(HWSI_SDK_COMPILE_OPTIONS)
if(APPLE)
    list(APPEND HWSI_SDK_COMPILE_OPTIONS
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>
    )
    set(HWSI_APPLE_FRAMEWORKS
        "-framework Foundation"
        "-framework Metal"
        "-framework QuartzCore"
        "-framework AppKit"
        "-framework CoreGraphics"
        "-framework GameController"
    )
    target_link_libraries(hedgehog PUBLIC ${HWSI_APPLE_FRAMEWORKS})
else()
    find_package(Threads REQUIRED)
    target_link_libraries(hedgehog PUBLIC Threads::Threads)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    list(APPEND HWSI_SDK_COMPILE_OPTIONS -Wall -Wextra -Wpedantic)
endif()
target_compile_options(hedgehog PRIVATE ${HWSI_SDK_COMPILE_OPTIONS})

# ---- Vulkan Explicit Pacing & Telemetry Layer ----
if(HWSI_BUILD_LAYER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/layer/hwsi_layer.cpp")
    find_package(Vulkan QUIET)
    if(Vulkan_FOUND)
        add_library(VkLayer_hedgehog_macos_latency SHARED
            src/layer/hwsi_layer.cpp
        )
        target_compile_definitions(VkLayer_hedgehog_macos_latency PRIVATE VK_ENABLE_BETA_EXTENSIONS)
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

    add_executable(test_c11_headers tests/test_c11_headers.c)
    set_target_properties(test_c11_headers PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_include_directories(test_c11_headers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(test_c11_headers PRIVATE -Wall -Wextra -pedantic-errors)
    endif()
    add_test(NAME test_c11_headers COMMAND test_c11_headers)

    if(UNIX)
        add_test(NAME test_fault_breaks_apply
            COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_fault_breaks.py" --check-only)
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
        target_compile_definitions(test_layer_pacer PRIVATE VK_ENABLE_BETA_EXTENSIONS)
        target_include_directories(test_layer_pacer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(test_layer_pacer PRIVATE hedgehog Vulkan::Vulkan ${CMAKE_DL_LIBS})
        add_dependencies(test_layer_pacer VkLayer_hedgehog_macos_latency)
        add_test(NAME test_layer_pacer COMMAND test_layer_pacer)
    endif()

    if(APPLE)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_metal_presenter_macos.mm")
            # Build the SDK sources once for this executable so only the
            # instrumented presenter is linked and the SDK stays hook-free.
            add_executable(test_metal_presenter_macos
                tests/test_metal_presenter_macos.mm
                ${HWSI_SDK_SOURCES}
            )
            target_include_directories(test_metal_presenter_macos PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_SOURCE_DIR}/src
            )
            target_compile_definitions(test_metal_presenter_macos PRIVATE HWSI_METAL_PRESENTER_TESTS)
            target_compile_options(test_metal_presenter_macos PRIVATE ${HWSI_SDK_COMPILE_OPTIONS})
            target_link_libraries(test_metal_presenter_macos PRIVATE ${HWSI_APPLE_FRAMEWORKS})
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
