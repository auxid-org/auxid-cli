// auxid: packages, which are libraries by IASoft that were validated before they were published.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#pragma once

#include "project.hpp"

namespace cli
{
  // auxid packages [words]
  auto list_packages(const Args &given) -> int;
  // auxid add package <name>[@version]
  auto add_package(const Args &given) -> int;
  // auxid update
  auto update(const Args &given) -> int;
  // The SHA-256 of all files at a commit, with those of the submodules that are named. git itself only has SHA-1. Empty
  // if something is not there.
  auto hash_files(const std::filesystem::path &dir, const std::string &commit, const Args &submodules) -> std::string;
  // Of the Auxid in a project.
  auto library_version(const std::filesystem::path &root) -> std::string;
  // What it is, and how to use it. False if there is no such package.
  auto print_package(llvm::StringRef name) -> bool;
  // Where its source is in the project, with a slash at the end, and slashes on Windows too. Empty if there is no such
  // package.
  auto code_of_package(const Project &p, llvm::StringRef name) -> std::string;
  // Whether each package in the project is as it was validated. Otherwise, why its marks cannot be believed.
  auto check_packages(const Project &p) -> std::string;
} // namespace cli
