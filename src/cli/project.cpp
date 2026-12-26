// auxid: the project file, and what every command needs.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "project.hpp"

#include "paint.hpp"
#include "system.hpp"
#include "toml.hpp"

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/raw_ostream.h>

#include <chrono>
#include <map>
#include <thread>

using namespace llvm;
namespace fs = std::filesystem;
using av::Color, av::paint;

namespace cli
{
  auto fail(const Twine &why) -> int
  {
    errs() << paint(Color::Red, "auxid: ", true) << why << "\n";
    return 2;
  }

  auto read(const std::string &path) -> std::optional<std::string>
  {
    const auto text = MemoryBuffer::getFile(path);
    return text ? std::optional((*text)->getBuffer().str()) : std::nullopt;
  }

  auto write(const fs::path &path, StringRef text) -> bool
  {
    std::error_code failed;
    fs::create_directories(path.parent_path(), failed);
    raw_fd_ostream out(path.string(), failed);
    if (failed)
      return false;
    out << text;
    return true;
  }

  auto run(const std::string &program, Args args, const std::string &log) -> int
  {
    const auto found = av::find_program(program);
    if (!found)
      return 127;
    args.insert(args.begin(), *found);
    const std::vector<StringRef> refs(args.begin(), args.end());
    outs().flush();
    if (log.empty())
      return sys::ExecuteAndWait(*found, refs);
    av::start_log(log);
    return sys::ExecuteAndWait(*found, refs, std::nullopt, {StringRef(), StringRef(log), StringRef(log)});
  }

  auto run_shown(const std::string &what, const std::string &program, const Args &args, const std::string &log) -> int
  {
    if (!av::Progress::is_shown())
    {
      errs() << what << "\n";
      return run(program, args, log);
    }
    const auto found = av::find_program(program);
    if (!found)
      return 127;
    std::vector<StringRef> refs = {*found};
    refs.insert(refs.end(), args.begin(), args.end());
    outs().flush();
    av::start_log(log);
    bool failed = false;
    const sys::ProcessInfo started = sys::ExecuteNoWait(
        *found, refs, std::nullopt, {StringRef(), StringRef(log), StringRef(log)}, 0, nullptr, &failed);
    if (failed)
      return -1;
    av::Progress progress;
    const auto start = std::chrono::steady_clock::now();
    while (true)
    {
      const sys::ProcessInfo now = sys::Wait(started, 0, nullptr, nullptr, true);
      if (now.Pid != 0)
        return now.ReturnCode;
      const std::string text = read(log).value_or("");
      const StringRef last = StringRef(text).rtrim().rsplit('\n').second;
      const std::string step = last.starts_with("[") ? " " + last.take_front(last.find(']') + 1).str() : "";
      const auto seconds =
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
      progress.show(what + step + (seconds > 1 ? ", " + std::to_string(seconds) + " s" : ""));
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }

  auto output_of(const std::string &program, const Args &args) -> std::string
  {
    SmallString<128> log;
    if (sys::fs::createTemporaryFile("auxid", "txt", log))
      return {};
    const int code = run(program, args, log.str().str());
    const std::string text = read(log.str().str()).value_or("");
    sys::fs::remove(log);
    return code == 0 ? StringRef(text).trim().str() : std::string();
  }

  auto read_project(std::string &why) -> std::optional<Project>
  {
    Project p;
    p.root = fs::current_path();
    for (fs::path d = p.root;; d = d.parent_path())
    {
      if (fs::exists(d / PROJECT_FILE))
      {
        p.root = d;
        p.found = true;
        break;
      }
      if (d == d.parent_path())
        break;
    }
    if (!p.found)
      return p;
    const std::string file = (p.root / PROJECT_FILE).string();
    const auto text = read(file);
    if (!text)
    {
      why = "cannot read " + file;
      return std::nullopt;
    }
    const auto settings = read_toml(*text, why);
    if (!settings)
    {
      why = file + ":" + why;
      return std::nullopt;
    }
    const std::map<std::string, std::string *> texts = {{"project.name", &p.name},
                                                        {"project.type", &p.type},
                                                        {"project.description", &p.description},
                                                        {"project.author", &p.author},
                                                        {"project.license", &p.license},
                                                        {"build.directory", &p.build},
                                                        {"validate.profile", &p.profile},
                                                        {"validate.compliance", &p.compliance},
                                                        {"validate.stack", &p.stack},
                                                        {"validate.goals", &p.goals}};
    const std::map<std::string, Args *> lists = {{"build.cmake", &p.cmake},
                                                 {"validate.paths", &p.paths},
                                                 {"libraries.believe", &p.believe},
                                                 {"libraries.exclude", &p.exclude},
                                                 {"sanitize.cmake", &p.sanitize_cmake},
                                                 {"sanitize.ctest", &p.sanitize_ctest}};
    for (const Setting &s : *settings)
    {
      const std::string name = s.table + "." + s.key;
      const auto as_text = texts.find(name);
      const auto as_list = lists.find(name);
      if (as_text == texts.end() && as_list == lists.end())
      {
        // A typing mistake would turn off what it was meant to turn on.
        std::string all;
        for (const auto &[n, _] : texts)
          all += (all.empty() ? "" : ", ") + n;
        for (const auto &[n, _] : lists)
          all += ", " + n;
        why = file + ":" + std::to_string(s.line) + ": there is no setting '" + (s.table.empty() ? s.key : name) +
              "'. There are " + all;
        return std::nullopt;
      }
      if (s.is_list != (as_list != lists.end()))
      {
        why = file + ":" + std::to_string(s.line) + ": '" + s.key + "' has to be " +
              (s.is_list ? "one text" : "a list of texts, in [ ]");
        return std::nullopt;
      }
      if (s.is_list)
        *as_list->second = s.values;
      else
        *as_text->second = s.values[0];
    }
    if (!p.build.empty() && !p.cmake.empty())
    {
      why =
          file + ": 'cmake' in [build] is for the build directory that auxid makes, and 'directory' names another one";
      return std::nullopt;
    }
    return p;
  }
} // namespace cli
