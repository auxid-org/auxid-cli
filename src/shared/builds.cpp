// auxid: several builds at once, and what compile_commands.json leaves out.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// Several build directories at once (-p a -p b), and what a compile_commands.json leaves out. CMake writes neither the
// modules of an installed library nor what a custom command compiles into it, but Ninja knows both. So the validator
// makes one compile_commands.json of all of that, in a temporary directory.

#include "database.hpp"
#include "system.hpp"

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>

#include <filesystem>
#include <fstream>
#include <set>

using namespace llvm;
namespace fs = std::filesystem;

namespace av
{
  namespace
  {
    auto read_list(const std::string &path) -> std::optional<json::Array>
    {
      const auto text = MemoryBuffer::getFile(path);
      if (!text)
        return std::nullopt;
      auto value = json::parse((*text)->getBuffer());
      if (!value)
      {
        consumeError(value.takeError());
        return std::nullopt;
      }
      if (json::Array *all = value->getAsArray())
        return std::move(*all);
      return std::nullopt;
    }

    auto full_name(const json::Object &o) -> std::string
    {
      const fs::path file = o.getString("file").value_or("").str();
      return (file.is_absolute() ? file : fs::path(o.getString("directory").value_or("").str()) / file)
          .lexically_normal()
          .string();
    }

    auto is_module(StringRef file) -> bool
    {
      return file.ends_with(".cppm") || file.ends_with(".ixx") || file.ends_with(".mpp") || file.ends_with(".ccm") ||
             file.ends_with(".cxxm");
    }

    auto is_cpp(StringRef file) -> bool
    {
      return is_module(file) || file.ends_with(".cpp") || file.ends_with(".cc") || file.ends_with(".cxx");
    }

    // The part of a command that compiles, as in `cd x && clang++ -c a.cpp`. Empty if there is none.
    auto compiling_part(StringRef command) -> std::string
    {
      SmallVector<StringRef> parts;
      command.split(parts, " && ");
      for (const StringRef part : parts)
      {
        const std::vector<std::string> words = split_command(part);
        if (words.empty())
          continue;
        const bool is_launched = words.size() > 1 && StringRef(sys::path::stem(words.front())).ends_with("ccache");
        const StringRef program = sys::path::stem(words[is_launched ? 1 : 0]);
        if (program.contains("scan-deps") || !(program.contains("clang") || program == "c++" || program == "cl"))
          continue;
        if (is_contained(words, "-c") || is_contained(words, "/c") || is_contained(words, "--precompile"))
          return part.trim().str();
      }
      return "";
    }

    // What Ninja would run in a build directory. Empty if there is no Ninja, or it does not know the directory.
    auto ask_ninja(const std::string &build) -> json::Array
    {
      std::string program = "ninja";
      if (const auto cache = MemoryBuffer::getFile(build + "/CMakeCache.txt"))
      {
        const StringRef text = (*cache)->getBuffer();
        if (const size_t at = text.find("CMAKE_MAKE_PROGRAM:"); at != StringRef::npos)
          program = text.substr(at).split('\n').first.split('=').second.trim().str();
      }
      const auto path = find_program(program);
      SmallString<128> out;
      if (!path || sys::fs::createTemporaryFile("auxid-ninja", "json", out))
        return {};
      std::string why;
      const int code = run_limited(*path, {*path, "-C", build, "-t", "compdb"},
                                   {StringRef(""), StringRef(out), StringRef("")}, 60, &why);
      auto all = code == 0 ? read_list(out.str().str()) : std::nullopt;
      sys::fs::remove(out);
      return all ? std::move(*all) : json::Array();
    }
  } // namespace

  auto files_of_ninja(const std::string &build) -> std::set<std::string>
  {
    std::set<std::string> files;
    if (!fs::exists(build + "/build.ninja"))
      return files;
    for (const json::Value &v : ask_ninja(build))
      if (const json::Object *o = v.getAsObject())
        if (const std::string file = full_name(*o); (is_cpp(file) || StringRef(file).ends_with(".c")) &&
                                                    !compiling_part(o->getString("command").value_or("")).empty())
          files.insert(file);
    return files;
  }

  auto join_builds(const std::vector<std::string> &builds, std::string &why) -> std::optional<std::string>
  {
    json::Array all;
    bool needed = builds.size() > 1;
    for (const std::string &build : builds)
    {
      auto listed = read_list(build + "/compile_commands.json");
      const bool has_ninja = fs::exists(build + "/build.ninja");
      if (!listed && !has_ninja)
      {
        if (builds.size() == 1)
          return ""; // Clang's own message is right for this.
        why = build + " has no compile_commands.json that can be read, and no build.ninja";
        return std::nullopt;
      }
      std::set<std::string> known;
      const bool only_modules = listed.has_value();
      if (listed)
        for (json::Value &v : *listed)
        {
          if (const json::Object *o = v.getAsObject())
            known.insert(full_name(*o));
          all.push_back(std::move(v));
        }
      if (!has_ninja)
        continue;
      for (json::Value &v : ask_ninja(build))
      {
        json::Object *o = v.getAsObject();
        const std::string file = o ? full_name(*o) : "";
        // If there is a list, only what the files in it need is missing: the project did not mean to check the others.
        if (!o || !(only_modules ? is_module(file) : is_cpp(file)) || known.count(file) != 0)
          continue;
        const std::string command = compiling_part(o->getString("command").value_or(""));
        if (command.empty())
          continue;
        (*o)["command"] = command;
        all.push_back(std::move(v));
        needed = true;
      }
    }
    if (!needed)
      return "";
    SmallString<128> dir;
    if (sys::fs::createUniqueDirectory("auxid-builds", dir))
    {
      why = "cannot make a temporary directory";
      return std::nullopt;
    }
    const std::string path = dir.str().str();
    std::string text;
    raw_string_ostream(text) << json::Value(std::move(all));
    std::ofstream(path + "/compile_commands.json", std::ios::binary) << text;
    return path;
  }
} // namespace av
