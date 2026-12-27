# auxid: One command for every tool.
#
# Copyright (C) 2026 I-A-S (ias@iasoft.dev)
# Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
#
# SPDX-License-Identifier: Apache-2.0 OR MIT
# This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
# Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

auxid_add_tool(auxid
    ask.cpp
    build.cpp
    cases.cpp
    create.cpp
    edit.cpp
    fuzz.cpp
    help.cpp
    library.cpp
    main.cpp
    packages.cpp
    profile.cpp
    project.cpp
    table.cpp
    toml.cpp
    untested.cpp
)

# `auxid new` gives projects the Auxid that is built here. Without git, as in an archive of the source, the tag has to do.
set(library "${auxid_cli_ROOT}/libauxid")
file(STRINGS "${library}/CMakeLists.txt" library_version REGEX "^project\\(Auxid VERSION [0-9.]+")
string(REGEX REPLACE ".*VERSION ([0-9.]+).*" "\\1" library_version "${library_version}")
set(library_ref "v${library_version}")
if(EXISTS "${library}/.git")
    execute_process(COMMAND git -C "${library}" rev-parse HEAD
        OUTPUT_VARIABLE commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE failed)
    execute_process(COMMAND git -C "${library}" rev-parse --absolute-git-dir
        OUTPUT_VARIABLE git_dir OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT failed)
        set(library_ref "${commit}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${git_dir}/HEAD")
    endif()
endif()
set_source_files_properties(main.cpp create.cpp packages.cpp PROPERTIES COMPILE_DEFINITIONS
    "AUXID_LIBRARY_VERSION=\"${library_version}\";AUXID_LIBRARY_REF=\"${library_ref}\"")

# The hosted table of versions, see table/README.md. Without a key in signers.pub, nothing is looked up.
file(STRINGS "${auxid_cli_ROOT}/table/signers.pub" signers REGEX "^ssh-ed25519 ")
list(TRANSFORM signers REPLACE "^ssh-ed25519 ([A-Za-z0-9+/=]+).*" "\\1")
list(JOIN signers "," signers)
file(STRINGS "${auxid_cli_ROOT}/table/versions.toml" serial REGEX "^serial = ")
string(REGEX REPLACE "[^0-9]" "" serial "${serial}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${auxid_cli_ROOT}/table/signers.pub" "${auxid_cli_ROOT}/table/versions.toml")
set_source_files_properties(table.cpp PROPERTIES COMPILE_DEFINITIONS
    "AUXID_TABLE_SIGNERS=\"${signers}\";AUXID_TABLE_SERIAL=${serial}")
target_link_libraries(auxid PRIVATE auxid_monocypher)

# `auxid profile` reads the debug info of programs.
target_link_libraries(auxid PRIVATE LLVMSymbolize)

# It runs the other tools.
add_dependencies(auxid auxid-validator auxid-migrate)
