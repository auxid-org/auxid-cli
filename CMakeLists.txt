# auxid: The command line tools of Auxid.
#
# Copyright (C) 2026 I-A-S (ias@iasoft.dev)
# Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
#
# SPDX-License-Identifier: Apache-2.0 OR MIT
# This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
# Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

cmake_minimum_required(VERSION 3.28)

project(auxid-cli VERSION 0.15.2)
enable_testing()

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(auxid_cli_IS_TOP_LEVEL ON)
else()
    set(auxid_cli_IS_TOP_LEVEL OFF)
endif()

set(auxid_cli_ROOT "${CMAKE_CURRENT_LIST_DIR}" CACHE INTERNAL "")

if(TARGET libauxid)
    message(STATUS "auxid: Using external LibAuxid provided by parent project")
else()
    message(STATUS "auxid: Building standalone, using local LibAuxid submodule")
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libauxid/CMakeLists.txt")
        message(FATAL_ERROR "LibAuxid submodule missing! Run: git submodule update --init --recursive")
    endif()
    add_subdirectory(libauxid)
endif()

auxid_setup_project()

option(auxid_cli_PORTABLE "Link what other computers may not have into the programs" OFF)
option(auxid_cli_BUILD_TESTS "Add the test suites" ${auxid_cli_IS_TOP_LEVEL})

include(cmake/find_deps.cmake)

add_subdirectory(src)

if(auxid_cli_BUILD_TESTS)
    add_subdirectory(tests)
endif()
