// auxid: makes new projects, and new files in them.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#pragma once

#include "project.hpp"
#include "table.hpp"

namespace cli
{
  // `auxid new`. Asks for what the arguments do not say, if somebody is there to answer.
  auto make_project(const Args &given) -> int;
  // `auxid add`
  auto add_files(const Args &given) -> int;

  // The target with the code of the project. Programs keep it in a library of its own, for the tests.
  // The newest Auxid that was tested with these tools. Its hash is empty if it is the one of this release.
  auto tested_library(bool look) -> Library;
  auto code_target(const Project &p) -> std::string;
  // Puts a line at the end of a CMake command, as in add_library(name ... <here>). `after` has to be in it too.
  // Nothing if there is no such command.
  auto add_to_command(llvm::StringRef text, llvm::StringRef command, llvm::StringRef after, llvm::StringRef line)
      -> std::optional<std::string>;
} // namespace cli
