# auxid: The command line tools of Auxid.
#
# Copyright (C) 2026 I-A-S (ias@iasoft.dev)
# Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
#
# SPDX-License-Identifier: Apache-2.0 OR MIT
# This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
# Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Every suite is a script that gets the path of the validator and exits with 0 if all is well.
set(suites
    cli/build
    cli/profile
    cli/cli
    cli/debug
    cli/edit
    cli/help
    cli/install
    cli/packages
    cli/questions
    cli/table
    migrate/migrate
    migrate/fix
    migrate/remove
    validator/rules
    validator/rulebook
    validator/proofs
    validator/compare
    validator/normal
    validator/modules
    validator/builds
    validator/attacks
    validator/hardening
    validator/believed
    validator/agent
    validator/sanitize
    validator/compliance
    validator/inputs
    validator/hints
    validator/arithmetic
    validator/library
    validator/link
    validator/tables
)

# The limits are only for what hangs. The machines of GitHub need several times as long as a desktop computer.
foreach(path IN LISTS suites)
    get_filename_component(suite "${path}" NAME)
    add_test(NAME ${suite}
             COMMAND Python3::Interpreter "${CMAKE_CURRENT_LIST_DIR}/${path}.py" $<TARGET_FILE:auxid-validator>)
    set_tests_properties(${suite} PROPERTIES TIMEOUT 900
                         ENVIRONMENT_MODIFICATION "PYTHONUTF8=set:1;PYTHONUNBUFFERED=set:1;AUXID_TABLE=set:none")
    # Some suites also compile code. They need Clang, and use the one that builds the validator if it is.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        set_tests_properties(${suite} PROPERTIES ENVIRONMENT "AUXID_CLANG=${CMAKE_CXX_COMPILER}")
    endif()
endforeach()

# Builds Auxid, twice.
set_tests_properties(cli proofs packages fix PROPERTIES TIMEOUT 2400)
# It runs four provers at a time, and each of them has a limit of a minute.
set_tests_properties(proofs PROPERTIES PROCESSORS 4)

# Runs programs hundreds of times, some of them one after the other.
set_tests_properties(sanitize PROPERTIES TIMEOUT 2400)

# Without a debugger that may run programs.
set_tests_properties(debug PROPERTIES SKIP_RETURN_CODE 77)
