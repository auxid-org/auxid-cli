# auxid: The command line tools of Auxid.
#
# Copyright (C) 2026 I-A-S (ias@iasoft.dev)
# Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
#
# SPDX-License-Identifier: Apache-2.0 OR MIT
# This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
# Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

include(FetchContent)

# Clang, built from source with the rest of the project. Only the libraries a target links are
# built. To reuse an unpacked llvm-project tree, set FETCHCONTENT_SOURCE_DIR_LLVM to its path.
# Not a choice: the validator links both. A build directory of an older version has only clang here.
set(LLVM_ENABLE_PROJECTS "clang;clang-tools-extra" CACHE STRING "" FORCE)
# Defaults that keep the build small; override any of them with -D.
set(CLANG_TIDY_ENABLE_STATIC_ANALYZER OFF CACHE BOOL "") # Only a few checks of clang-tidy are used.
# Clang parses code for every target regardless; this only selects code generators, and which headers are generated:
# without AArch64 there is no arm_neon.h, and code for ARM could only be checked on ARM.
set(LLVM_TARGETS_TO_BUILD "Native;AArch64" CACHE STRING "")
set(LLVM_INCLUDE_TESTS OFF CACHE BOOL "")
set(LLVM_INCLUDE_BENCHMARKS OFF CACHE BOOL "")
set(LLVM_INCLUDE_EXAMPLES OFF CACHE BOOL "")
set(LLVM_INCLUDE_DOCS OFF CACHE BOOL "")
set(LLVM_ENABLE_ZLIB OFF CACHE STRING "")
# Clang from Linux distributions compresses parts of modules with it, and only what is linked in works everywhere.
find_package(zstd QUIET)
if(TARGET zstd::libzstd_static)
    set(LLVM_ENABLE_ZSTD ON CACHE STRING "")
    set(LLVM_USE_STATIC_ZSTD ON CACHE BOOL "")
else()
    set(LLVM_ENABLE_ZSTD OFF CACHE STRING "")
endif()
set(LLVM_ENABLE_LIBXML2 OFF CACHE STRING "")
set(LLVM_ENABLE_LIBEDIT OFF CACHE STRING "")
# Clang refuses modules from a compiler with another revision in its version. So the validator gets the revision of the
# compiler that builds it, such as "(++20261215074230+8bd1f7f0e771)" from apt.llvm.org, or none if that has none.
# LLVM would otherwise look for a git revision and find the one of this project.
set(LLVM_APPEND_VC_REV OFF CACHE BOOL "")
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT DEFINED LLVM_FORCE_VC_REVISION)
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" --version OUTPUT_VARIABLE version ERROR_QUIET)
    if(version MATCHES "clang version [^\n(]*\\(([^ )\n]+) ([^ )\n]+)\\)")
        set(LLVM_FORCE_VC_REPOSITORY "${CMAKE_MATCH_1}" CACHE STRING "")
        set(LLVM_FORCE_VC_REVISION "${CMAKE_MATCH_2}" CACHE STRING "")
    elseif(version MATCHES "clang version [^\n(]*\\(([^ )\n]+)\\)")
        set(LLVM_FORCE_VC_REVISION "${CMAKE_MATCH_1}" CACHE STRING "")
    endif()
endif()
# The name of the system has to match as well: LLVM says x86_64-unknown-linux-gnu, and Ubuntu x86_64-pc-linux-gnu.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT DEFINED LLVM_DEFAULT_TARGET_TRIPLE)
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-target-triple
                    OUTPUT_VARIABLE triple OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(triple)
        set(LLVM_DEFAULT_TARGET_TRIPLE "${triple}" CACHE STRING "")
    endif()
endif()
# Must match Auxid, which compiles its importers with -fno-exceptions and -fno-rtti.
set(LLVM_ENABLE_EH OFF CACHE BOOL "")
set(LLVM_ENABLE_RTTI OFF CACHE BOOL "")

set(AUXID_LLVM_VERSION 23.1.8)
FetchContent_Declare(
    llvm
    URL      https://github.com/llvm/llvm-project/releases/download/llvmorg-${AUXID_LLVM_VERSION}/llvm-project-${AUXID_LLVM_VERSION}.src.tar.xz
    URL_HASH SHA256=3c29e3e3f31b01df916fabbbf3590bb1901e6e88f96daa1891f9722a33916433
    SOURCE_SUBDIR llvm
    EXCLUDE_FROM_ALL
)

# A function, so that the variables set for LLVM do not reach the tools.
function(auxid_fetch_clang)
    # The standard LLVM is written in. Its headers also work from C++20.
    set(CMAKE_CXX_STANDARD 17)

    # Auxid's toolchain files set CMAKE_SYSTEM_NAME, so CMake calls every build a cross build.
    # LLVM would then configure and build a second LLVM for its build tools, so tell it when
    # the host can run what is built.
    string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" host_arch)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" target_arch)
    foreach(arch IN ITEMS host_arch target_arch)
        string(REGEX REPLACE "^amd64$" "x86_64" ${arch} "${${arch}}")
        string(REGEX REPLACE "^aarch64$" "arm64" ${arch} "${${arch}}")
    endforeach()
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL CMAKE_SYSTEM_NAME AND host_arch STREQUAL target_arch)
        set(CMAKE_CROSSCOMPILING FALSE)
    endif()

    FetchContent_MakeAvailable(llvm)

    # LLVM's targets do not carry their include directories inside the build tree.
    add_library(auxid_clang INTERFACE)
    add_library(auxid::clang ALIAS auxid_clang)
    target_include_directories(auxid_clang SYSTEM INTERFACE
        "${llvm_SOURCE_DIR}/llvm/include"
        "${llvm_BINARY_DIR}/include"
        "${llvm_SOURCE_DIR}/clang/include"
        "${llvm_BINARY_DIR}/tools/clang/include"
        "${llvm_SOURCE_DIR}/clang-tools-extra"
    )
    target_link_libraries(auxid_clang INTERFACE
        clangTooling
        clangASTMatchers
        clangFrontend
        clangIndex
        clangAST
        clangBasic
        clangLex
        clangSema
        clangSerialization
    )

    # Where the build puts Clang's own headers, such as stddef.h. A tool that parses code needs them,
    # and has to depend on clang-resource-headers.
    string(REGEX MATCH "^[0-9]+" major "${AUXID_LLVM_VERSION}")
    if(CMAKE_CONFIGURATION_TYPES)
        set(config "/$<CONFIG>")
    endif()
    target_compile_definitions(auxid_clang INTERFACE
        AUXID_RESOURCE_DIR="${llvm_BINARY_DIR}${config}/lib/clang/${major}"
    )
    set(auxid_cli_RESOURCE_DIR "${llvm_BINARY_DIR}${config}/lib/clang/${major}" PARENT_SCOPE)
    set(auxid_cli_LLVM_LICENSE "${llvm_SOURCE_DIR}/llvm/LICENSE.TXT" PARENT_SCOPE)
endfunction()

auxid_fetch_clang()

# Checks the signature of the hosted table. Only its two C files are used, not its own build.
FetchContent_Declare(
    monocypher
    GIT_REPOSITORY https://github.com/LoupVaillant/Monocypher.git
    GIT_TAG        0d85f98c9d9b0227e42cf795cb527dff372b40a4 # 4.0.2
    SOURCE_SUBDIR  no-cmake-here
)
FetchContent_MakeAvailable(monocypher)
add_library(auxid_monocypher STATIC
    "${monocypher_SOURCE_DIR}/src/monocypher.c"
    "${monocypher_SOURCE_DIR}/src/optional/monocypher-ed25519.c"
)
target_include_directories(auxid_monocypher SYSTEM PUBLIC "${monocypher_SOURCE_DIR}/src" "${monocypher_SOURCE_DIR}/src/optional")
