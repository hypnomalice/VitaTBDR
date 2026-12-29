# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

add_executable(vitatbdr_plugin
    src/main.c
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/vtbdr_config.c"
)

target_include_directories(vitatbdr_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
)

target_compile_options(vitatbdr_plugin PRIVATE
    -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter
    -fno-builtin -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
)

target_link_options(vitatbdr_plugin PRIVATE
    -Wl,-q -nostdlib
)

target_link_libraries(vitatbdr_plugin PRIVATE
    taihen_stub
    SceLibKernel_stub
    SceIofilemgr_stub
    SceAppMgr_stub
    SceDisplay_stub
    SceGxm_stub
    SceSysmem_stub
    gcc
)

vita_create_self(vitatbdr.suprx vitatbdr_plugin
    CONFIG "${CMAKE_CURRENT_SOURCE_DIR}/exports.yml"
    UNSAFE
)
