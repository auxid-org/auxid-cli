// auxid: the project file, and what every command needs.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#pragma once

#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/Twine.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace cli
{
  using Args = std::vector<std::string>;

  inline constexpr const char *PROJECT_FILE = "auxid.toml";

  struct Project
  {
    std::filesystem::path root;
    std::string build; // Empty if auxid makes its own.
    Args cmake;        // For configuring its own.
    Args paths;
    Args exclude; // Other libraries,
    Args believe; // and those that are checked in a project of their own.
    std::string profile;
    std::string compliance;
    std::string stack;   // Of a thread, such as "24K".
    std::string goals;   // "off" for no missing-goal.
    Args sanitize_cmake; // For --sanitize.
    Args sanitize_ctest;
    bool found = false; // Whether there is a project file.

    // For the files that `auxid add` makes.
    std::string name;
    std::string type;
    std::string description;
    std::string author;
    std::string license;
  };

  // Prints it, and returns the exit code for "could not run".
  auto fail(const llvm::Twine &why) -> int;
  auto read(const std::string &path) -> std::optional<std::string>;
  // Makes the folders too.
  auto write(const std::filesystem::path &path, llvm::StringRef text) -> bool;
  // Runs a program. With a log, everything that it prints goes there.
  auto run(const std::string &program, Args args, const std::string &log = "") -> int;
  // The same with a log, and `what` as progress. In a terminal, how far Ninja is stands next to it.
  auto run_shown(const std::string &what, const std::string &program, const Args &args, const std::string &log) -> int;
  // What a program prints. Empty if it fails.
  auto output_of(const std::string &program, const Args &args) -> std::string;
  // Reads auxid.toml, here or above. It may be missing, because everything in it has a default.
  auto read_project(std::string &why) -> std::optional<Project>;
} // namespace cli
