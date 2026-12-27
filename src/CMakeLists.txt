# auxid: The command line tools of Auxid.
#
# Copyright (C) 2026 I-A-S (ias@iasoft.dev)
# Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
#
# SPDX-License-Identifier: Apache-2.0 OR MIT
# This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
# Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

# What every tool needs.
add_library(auxid_shared STATIC
    shared/builds.cpp
    shared/database.cpp
    shared/paint.cpp
    shared/places.cpp
    shared/rules.cpp
    shared/system.cpp
)
target_include_directories(auxid_shared PUBLIC shared)

# libauxid brings the compiler flags of Rigid C++, such as -fno-exceptions and checked arithmetic.
target_link_libraries(auxid_shared PUBLIC libauxid auxid::clang)
target_compile_options(auxid_shared PUBLIC -Wall -Wextra)
target_compile_definitions(auxid_shared PUBLIC
    AUXID_CLANG="${CMAKE_CXX_COMPILER}"
    AUXID_ROOT_DIR="${auxid_cli_ROOT}"
    AUXID_VERSION="${auxid-cli_VERSION}"
)
if(WIN32)
    target_compile_definitions(auxid_shared PUBLIC _CRT_SECURE_NO_WARNINGS) # For getenv.
endif()

# A tool is one program. All of them go into the same directory, where they find each other.
function(auxid_add_tool name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE auxid_shared)
    if(auxid_cli_PORTABLE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(${name} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
    install(TARGETS ${name} RUNTIME DESTINATION bin COMPONENT auxid)
    if(WIN32)
        target_sources(${name} PRIVATE "${auxid_cli_ROOT}/src/shared/utf8.manifest")
    endif()
endfunction()

add_subdirectory(validator)
add_subdirectory(migrate)
add_subdirectory(cli)

# What the tools need while they run. src/shared/places.cpp has the same list. To install only this and not a part of
# LLVM: cmake --install <build> --component auxid
install(DIRECTORY validator/lean "${auxid_cli_ROOT}/templates" "${auxid_cli_ROOT}/packages" DESTINATION share/auxid COMPONENT auxid)
install(DIRECTORY "${auxid_cli_ROOT}/docs" DESTINATION share/auxid COMPONENT auxid)
# For `auxid help`, which reads the declarations and the tests that show how they are used.
set(library "${auxid_cli_ROOT}/libauxid")
install(DIRECTORY "${library}/docs" DESTINATION share/auxid/library COMPONENT auxid)
install(FILES "${library}/README.md" DESTINATION share/auxid/library COMPONENT auxid)
install(DIRECTORY "${library}/src/ixx" DESTINATION share/auxid/library/src COMPONENT auxid)
install(DIRECTORY "${library}/include/auxid" DESTINATION share/auxid/library/include COMPONENT auxid
        FILES_MATCHING PATTERN "*.hpp" PATTERN vendor EXCLUDE)
install(DIRECTORY "${library}/tests/cpp" DESTINATION share/auxid/library/tests COMPONENT auxid)
install(FILES cli/debug.py cli/sampler.cpp "${auxid_cli_ROOT}/lean-toolchain" DESTINATION share/auxid COMPONENT auxid)
install(DIRECTORY "${auxid_cli_RESOURCE_DIR}/include" DESTINATION share/auxid/clang COMPONENT auxid)
install(FILES "${auxid_cli_LLVM_LICENSE}" DESTINATION share/auxid RENAME LICENSE-LLVM COMPONENT auxid) # It is inside.
install(FILES "${monocypher_SOURCE_DIR}/LICENCE.md" DESTINATION share/auxid RENAME LICENSE-MONOCYPHER COMPONENT auxid)
install(DIRECTORY "${auxid_cli_ROOT}/include/auxid" DESTINATION include COMPONENT auxid)
install(FILES "${auxid_cli_ROOT}/LICENSE-APACHE" "${auxid_cli_ROOT}/LICENSE-MIT" DESTINATION share/auxid COMPONENT auxid)

# The pages for `man` are made from the docs by the program itself. This is last, because it needs everything above.
install(CODE [[
    set(root "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}")
    if(NOT CMAKE_HOST_WIN32)
        execute_process(COMMAND "${root}/bin/auxid" help "--man=${root}/share/man/man1" RESULT_VARIABLE failed)
        if(failed)
            message(FATAL_ERROR "the pages for man could not be written")
        endif()
    endif()
]] COMPONENT auxid)
