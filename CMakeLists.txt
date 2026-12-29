# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

option(VITATBDR_HOST_ONLY "Build host-only VitaTBDR rule engine and tests without VitaSDK" OFF)
option(VITATBDR_BUILD_TESTS "Build VitaTBDR host unit tests" ON)

if(NOT VITATBDR_HOST_ONLY AND DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
endif()

project(VitaTBDR VERSION 1.0.0 LANGUAGES C)

if(NOT VITATBDR_HOST_ONLY AND NOT VITA)
    message(STATUS "VitaSDK toolchain not active; enabling VITATBDR_HOST_ONLY=ON")
    set(VITATBDR_HOST_ONLY ON CACHE BOOL "" FORCE)
endif()

add_library(VitaTBDRConfig STATIC src/vtbdr_config.c)
add_library(VitaTBDR::Config ALIAS VitaTBDRConfig)

set_target_properties(VitaTBDRConfig PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(VitaTBDRConfig
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

if(VITATBDR_HOST_ONLY)
    target_compile_options(VitaTBDRConfig PRIVATE -Wall -Wextra -Wpedantic -Wno-unused-parameter)
    if(VITATBDR_BUILD_TESTS)
        enable_testing()
        add_executable(test_vtbdr_config tests/test_vtbdr_config.c)
        target_link_libraries(test_vtbdr_config PRIVATE VitaTBDRConfig)
        target_compile_options(test_vtbdr_config PRIVATE -Wall -Wextra -Wpedantic)
        add_test(NAME test_vtbdr_config COMMAND test_vtbdr_config)
    endif()
else()
    target_compile_options(VitaTBDRConfig PRIVATE
        -Wall -Wextra -Wno-unused-parameter -fno-builtin
        -ffunction-sections -fdata-sections
        -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
    )
    add_subdirectory(plugin)
endif()
