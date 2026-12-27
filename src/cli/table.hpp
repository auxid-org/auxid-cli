// auxid: the table of versions, which is hosted and signed. table/README.md describes it.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#pragma once

#include "toml.hpp"

#include <llvm/ADT/StringRef.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace cli
{
  struct Library
  {
    std::string version;
    std::string commit;
    std::string hash; // Of its files, as hash_files() makes it.
  };

  struct Table
  {
    unsigned serial = 0;            // Every new table has a larger one.
    std::vector<Library> libraries; // Every libauxid that it knows.
    std::vector<std::string>
        supported;                 // The versions of libauxid that were tested with these tools. The newest is first.
    std::vector<Setting> packages; // Their tables are "package iamath", "versions iamath" and "sha256 iamath".
    std::string text;              // With its signature.
  };

  // Where a project keeps the table that its packages came from. Then every computer can check them without a network.
  constexpr const char *PROJECT_TABLE = "packages/auxid.table";

  // Whether version `a` is newer than `b`: "0.15.10" is newer than "0.15.9".
  auto is_newer(llvm::StringRef a, llvm::StringRef b) -> bool;

  // Nothing if IASoft did not sign it, or if these tools cannot read it. Then `why` says which.
  auto read_table(const std::string &text, std::string &why) -> std::optional<Table>;

  // The newest table that this computer has seen. With `look`, it is fetched first, once in a run. If that fails, it
  // says so and takes the one from before. Nothing if there is none.
  auto newest_table(bool look) -> const Table *;

  // The one in a project. Nothing if there is none, or if it is not signed.
  auto project_table(const std::filesystem::path &root) -> std::optional<Table>;
} // namespace cli
