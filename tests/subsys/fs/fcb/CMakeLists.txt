# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(fs_fcb)

# Exclude the simulator-only power-cut tests from normal FCB builds.
list(REMOVE_ITEM app_sources
  "${CMAKE_CURRENT_SOURCE_DIR}/src/fcb_test_powercut.c"
)

# Include them only for the dedicated power-cut scenario.
if(FCB_POWERCUT_TEST)
  list(APPEND app_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fcb_test_powercut.c"
  )
endif()

FILE(GLOB app_sources src/*.c)
if(NOT CONFIG_FCB_ALLOW_FIXED_ENDMARKER)
  list(REMOVE_ITEM "src/fcb_test_crc_disabled_after_enabled.c")
endif()
target_sources(app PRIVATE ${app_sources})
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/fs/fcb)
