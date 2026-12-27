// auxid: one command for every Auxid tool, and for new projects.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// Only a front end. It finds out what to pass to the other programs, which all work without it.

#include "build.hpp"
#include "cases.hpp"
#include "create.hpp"
#include "edit.hpp"
#include "database.hpp"
#include "help.hpp"
#include "packages.hpp"
#include "paint.hpp"
#include "places.hpp"
#include "project.hpp"
#include "system.hpp"

#include <clang/Basic/Version.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/StringSwitch.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/InitLLVM.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/Regex.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace llvm;
namespace fs = std::filesystem;
using av::Color, av::paint, av::shorten;
using cli::Args, cli::Project, cli::PROJECT_FILE, cli::fail, cli::prepare, cli::print_end, cli::read, cli::read_project,
    cli::run, cli::write;

namespace
{
  // The other programs are next to this one.
  auto tool(const char *program, const std::string &name) -> std::string
  {
    const std::string self = sys::fs::getMainExecutable(program, reinterpret_cast<void *>(&cli::fail));
    return (fs::path(self).parent_path() / (name + av::EXE)).string();
  }

  // ---- Commands that check

  auto is_below(StringRef file, const std::string &folder) -> bool
  {
    const std::string f = shorten(folder);
    return file == f || file.starts_with(f + "/") || f == shorten(".");
  }

  // Runs the validator on what was asked for, or else on every file of the project.
  auto validate(const std::string &validator, StringRef command, Project &p, const Args &given, const fs::path &from)
      -> int
  {
    Args options;
    Args files;
    bool agent = false;
    for (const std::string &a : given)
    {
      agent = agent || a == "--agent";
      if (a == "--")
        return fail("compiler flags come from the build directory. Use auxid-validator itself to pass your own");
      if (a == "-p" || StringRef(a).starts_with("-p="))
        return fail(Twine("the build directory is 'directory' in [build] in ") + PROJECT_FILE);
      if (StringRef(a).starts_with("-"))
        options.push_back(a);
      else
        files.push_back((fs::path(a).is_absolute() ? fs::path(a) : from / a).string());
    }
    for (const std::string &f : files)
      if (!fs::exists(f))
        return fail(f + " does not exist");
    if (const std::string wrong = cli::check_packages(p); !wrong.empty())
      return fail(wrong);
    if (!prepare(p))
    {
      if (agent)
        outs() << "validator: INCOMPLETE, nothing was checked, because the project does not build\n";
      return 2;
    }
    std::string why;
    const std::set<std::string> all = av::compiled_files(p.build, why);
    const Args &wanted = files.empty() ? p.paths : files;
    std::map<std::string, std::string> chosen;
    std::set<std::string> used;
    for (const std::string &f : all)
    {
      const std::string name = shorten(f);
      if (StringRef(name).ends_with(".c") || av::is_outside(name) || is_below(name, p.build) ||
          av::is_in(name, p.exclude) || av::is_in(name, p.believe))
        continue;
      bool in = wanted.empty();
      for (const std::string &w : wanted)
        if (is_below(name, w))
        {
          in = true;
          used.insert(w);
        }
      if (in)
        chosen.emplace(name, f);
    }
    for (const std::string &f : files)
      if (!used.count(f))
        return fail(shorten(f) +
                    " is not compiled by this project, or it is excluded. A header is checked together with " +
                    "the files that include it");
    if (chosen.empty())
      return fail("the project has no C++ files to check");

    Args args = {command.str(), "-p=" + p.build, "--keep-modules=" + p.build + "/auxid-modules"};
    const auto pass = [&](const std::string &name, const std::string &value) {
      const std::string option = "--" + name + "=";
      if (!value.empty() && std::none_of(options.begin(), options.end(),
                                         [&](const std::string &o) { return StringRef(o).starts_with(option); }))
        args.push_back(option + value);
    };
    pass("profile", p.profile);
    pass("compliance", p.compliance);
    pass("stack", p.stack);
    pass("goals", p.goals);
    if (command == "check")
      pass("inputs", "200"); // Only functions that say what they do are tried, so this takes little time.
    for (const std::string &e : p.exclude)
      args.push_back("--exclude=" + e);
    for (const std::string &b : p.believe)
      args.push_back("--believe=" + b);
    if (std::any_of(options.begin(), options.end(), [](const std::string &o) {
          return StringRef(o).starts_with("--sanitize") || StringRef(o).starts_with("--failures") ||
                 StringRef(o).starts_with("--orders");
        }))
    {
      for (const std::string &c : p.sanitize_cmake)
        args.push_back("--sanitize-cmake=" + c);
      for (const std::string &c : p.sanitize_ctest)
        args.push_back("--sanitize-ctest=" + c);
      if (fs::exists(cli::CASES))
        args.push_back("--sanitize-cases=" +
                       (fs::path(validator).parent_path() / (std::string("auxid") + av::EXE)).string());
    }
    args.insert(args.end(), options.begin(), options.end());
    for (const auto &[_, f] : chosen)
      args.push_back(f);
    const int code = run(validator, args);
    return code == 127 ? fail(validator + " was not found") : code < 0 ? fail("the validator crashed") : code;
  }

  auto migrate(const std::string &program, Project &p, const Args &given) -> int
  {
    if (given.empty() || StringRef(given[0]).starts_with("-"))
      return fail("usage: auxid migrate report|baseline|check|fix|remove [options] [files or folders]");
    if (!prepare(p))
      return 2;
    Args args = {given[0], "-p=" + p.build};
    for (const std::string &e : p.exclude)
      args.push_back("--exclude=" + e);
    for (const std::string &b : p.believe)
      args.push_back("--believe=" + b);
    args.insert(args.end(), given.begin() + 1, given.end());
    if (std::none_of(given.begin() + 1, given.end(),
                     [](const std::string &a) { return !StringRef(a).starts_with("-"); }))
      args.insert(args.end(), p.paths.begin(), p.paths.end());
    const int code = run(program, args);
    return code == 127 ? fail(program + " was not found") : code < 0 ? fail("auxid-migrate crashed") : code;
  }

  // ---- debug

  // The LLDB that belongs to the Clang that builds the project, or else any other.
  auto find_lldb() -> std::string
  {
    const std::string clang = av::clang();
    const size_t at = clang.rfind("clang++");
    for (const std::string &name : {at == std::string::npos ? "" : clang.substr(0, at) + "lldb" + clang.substr(at + 7),
                                    std::string("lldb"), "lldb-" + std::to_string(LLVM_VERSION_MAJOR)})
      if (const auto found = name.empty() ? std::nullopt : av::find_program(name);
          found && sys::fs::can_execute(*found))
        return *found;
    return "";
  }

  // On macOS without developer mode, LLDB waits without a word for somebody to answer a dialog of the system.
  auto may_debug() -> bool
  {
#if defined(__APPLE__)
    SmallString<128> log;
    if (sys::fs::createTemporaryFile("auxid", "txt", log))
      return true;
    const int code = run("/usr/sbin/DevToolsSecurity", {"-status"}, log.str().str());
    const bool off = code == 0 && StringRef(read(log.str().str()).value_or("")).contains("disabled");
    sys::fs::remove(log);
    return !off;
#else
    return true;
#endif
  }

  constexpr const char *NO_DEBUGGING = "macOS only lets a debugger run programs in developer mode, which is off. "
                                       "To turn it on: sudo DevToolsSecurity -enable";

  auto debug_usage() -> int
  {
    errs() << "usage: auxid debug why [--seconds=N] <program> [arguments]\n"
              "       auxid debug hang [--seconds=N] <program> [arguments]\n"
              "       auxid debug who [--seconds=N] <value> <file>:<line> <program> [arguments]\n"
              "\n"
              "  why    where and with what values it crashes\n"
              "  hang   what every thread waits for, if it is still running after N seconds\n"
              "  who    which code changes a value, from the first time that the program gets to that line\n"
              "\n"
              "N is 10 if it is not given. The program has to be built with -g.\n";
    return 2;
  }

  // Runs a program once in LLDB, and prints the answer to one question.
  auto debug(Args given) -> int
  {
#if defined(_WIN32)
    if (!given.empty())
      return fail("'auxid debug' does not work on Windows yet");
#endif
    if (given.empty() || (given[0] != "why" && given[0] != "hang" && given[0] != "who"))
      return debug_usage();
    const std::string ask = given[0];
    given.erase(given.begin());
    unsigned seconds = 10;
    while (!given.empty() && StringRef(given[0]).starts_with("-"))
    {
      StringRef option = given[0];
      if (!option.consume_front("--seconds=") || option.getAsInteger(10, seconds) || seconds == 0 || seconds > 86400)
        return debug_usage();
      given.erase(given.begin());
    }
#if defined(__APPLE__)
    // On the Macs where this was tried, LLDB saw only some of the changes. No answer is better than a wrong one.
    if (ask == "who")
      return fail("'debug who' does not work on macOS yet, because LLDB misses changes there. It works on Linux");
#endif
    const size_t before = ask == "who" ? 2 : 0;
    if (given.size() <= before || (before && !Regex(".:[0-9]+$").match(given[1])))
      return debug_usage();
    const std::string program = fs::absolute(given[before]).string();
    if (!fs::is_regular_file(program) || !sys::fs::can_execute(program))
      return fail(program + " is not a program");
    const std::string lldb = find_lldb();
    if (lldb.empty())
      return fail("LLDB was not found. It comes with LLVM and with Xcode");
    if (!may_debug())
      return fail(NO_DEBUGGING);
    std::string why;
    const auto project = read_project(why);
    if (!project)
      return fail(why);

    SmallString<128> dir;
    if (sys::fs::createUniqueDirectory("auxid-debug", dir))
      return fail("cannot create a temporary directory");
    const fs::path temp = dir.str().str();
    json::Array args;
    for (size_t i = before + 1; i < given.size(); ++i)
      args.push_back(given[i]);
    json::Object question{{"ask", ask},
                          {"program", program},
                          {"args", std::move(args)},
                          {"seconds", seconds},
                          {"root", project->root.string()},
                          {"output", (temp / "output.txt").string()},
                          {"answer", (temp / "answer.txt").string()}};
    if (before)
    {
      question["value"] = given[0];
      question["at"] = given[1];
    }
    std::string text;
    raw_string_ostream(text) << json::Value(std::move(question));
    av::set_env("AUXID_ASK", text);
    write(temp / "output.txt", "");
    const std::string log = (temp / "lldb.txt").string();
    const std::string script = av::debug_script();
    const std::vector<std::string> line = {lldb, "--no-lldbinit", "--batch", "-o",
                                           "command script import '" + script + "'"};
    const std::vector<StringRef> refs(line.begin(), line.end());
    std::string answer;
    std::string problem;
    // LLDB sometimes crashes while it reads types. That says nothing about the program, so it gets a second chance.
    for (int attempt = 0; attempt < 2 && answer.empty(); ++attempt)
    {
      if (attempt != 0)
        errs() << "auxid: LLDB crashed, so the program is run a second time\n";
      // The script ends by itself. The limit is for an LLDB that is stuck.
      problem.clear();
      av::start_log(log);
      const int code = sys::ExecuteAndWait(lldb, refs, std::nullopt, {StringRef(""), StringRef(log), StringRef(log)},
                                           seconds + 60, 0, &problem);
      answer = read((temp / "answer.txt").string()).value_or("");
      if (code != -2 || StringRef(problem).contains("timed out"))
        break;
    }
    const auto [first, rest] = StringRef(answer).split('\n');
    int result = 2;
    if (answer.empty())
    {
      print_end(log);
      fail("LLDB did not answer" + (problem.empty() ? "" : ": " + problem));
    }
    else
    {
      outs() << rest;
      first.getAsInteger(10, result);
    }
    std::error_code failed;
    fs::remove_all(temp, failed);
    return result;
  }

  // ---- doctor

  auto doctor(const char *program) -> int
  {
    SmallString<128> log;
    if (sys::fs::createTemporaryFile("auxid", "txt", log))
      return fail("cannot create a temporary file");
    bool good = true;
    const auto line = [&](bool ok, bool needed, const std::string &name, const std::string &text) {
      outs() << (ok       ? paint(Color::Green, "ok") + "       "
                 : needed ? paint(Color::Red, "MISSING") + "  "
                          : paint(Color::Yellow, "not here") + " ")
             << paint(Color::Bold, name) << ": " << text << "\n";
      good = good && (ok || !needed);
    };
    // The first number that a program prints is its version.
    const auto version = [&](const std::string &name, const Args &args) -> std::string {
      if (run(name, args, log.str().str()) != 0)
        return "";
      static const Regex number("[0-9]+\\.[0-9]+(\\.[0-9]+)?");
      SmallVector<StringRef> m;
      const std::string text = read(log.str().str()).value_or("");
      return number.match(text, &m) ? m[0].str() : "?";
    };
    for (const char *name : {"auxid-validator", "auxid-migrate"})
    {
      const std::string path = tool(program, name);
      line(sys::fs::can_execute(path), true, name, path);
    }
    const std::string clang = version(av::clang(), {"--version"});
    line(!clang.empty(), true, "Clang",
         (clang.empty() ? "" : clang + ", ") + av::clang() +
             (clang.empty() || clang == CLANG_VERSION_STRING ? ""
                                                             : ". The validator has " CLANG_VERSION_STRING
                                                               " inside, so it compiles modules again"));
    const std::string cmake = version("cmake", {"--version"});
    int major = 0;
    int minor = 0;
    StringRef(cmake).split('.').first.getAsInteger(10, major);
    StringRef(cmake).split('.').second.split('.').first.getAsInteger(10, minor);
    line(std::pair(major, minor) >= std::pair(3, 28), true, "CMake",
         cmake.empty()
             ? "install 3.28 or newer"
             : cmake + (std::pair(major, minor) >= std::pair(3, 28) ? "" : " is too old. Install 3.28 or newer"));
    const std::string ninja = version("ninja", {"--version"});
    line(!ninja.empty(), true, "Ninja", ninja.empty() ? "CMake needs it for modules" : ninja);
    const std::string git = version("git", {"--version"});
    line(!git.empty(), false, "git", git.empty() ? "only for 'auxid new' and --since" : git);
    const std::string lean = version("lean", {"--version"});
    line(!lean.empty(), false, "Lean", lean.empty() ? "only for proofs. See https://lean-lang.org" : lean);
#if !defined(_WIN32) // 'auxid debug' does not work there yet.
    const std::string lldb = find_lldb();
    line(!lldb.empty() && may_debug(), false, "LLDB",
         lldb.empty()  ? "only for 'auxid debug'"
         : may_debug() ? lldb
                       : NO_DEBUGGING);
#endif
    sys::fs::remove(log);

    std::string why;
    const auto p = read_project(why);
    if (!p)
      line(false, true, "Project", why);
    else if (p->found)
      line(true, true, "Project", (p->root / PROJECT_FILE).string());
    else
      line(false, false, "Project",
           "no " + std::string(PROJECT_FILE) + " here or above, so every setting has its default");
    return good ? 0 : 1;
  }

  constexpr const char *USAGE =
      "usage: auxid <command>\n"
      "\n"
      "  new [type] [name]   make a new project. In a terminal, it asks what you want\n"
      "  add <what> <name>   make a class, source or test in the project, or add a package\n"
      "  packages [words]    list the libraries that can be added\n"
      "  update              move Auxid and the packages of the project to the newest tested versions\n"
      "  build [targets]     compile the project\n"
      "  test [name]         compile it, and run its tests\n"
      "  fuzz [program]      try many inputs made from the cases, also against another program\n"
      "  run [program]       compile it, and start it. Its arguments come after --\n"
      "  profile [program]   say where it spends its time, or with --memory, its memory\n"
      "  edit <what> <name>  replace a function or rename something, and check the result. Also show, uses, undo\n"
      "  validate [files]    check the project, or some of its files, with the validator\n"
      "  prove [files]       also check the proofs\n"
      "  report [files]      also list trusted code and what needs a proof\n"
      "  explain [rules]     say what rules want\n"
      "  migrate <command>   move a project to Strict: report, baseline, check, fix, remove\n"
      "  debug <question>    ask about one run of a program: why, hang or who\n"
      "  help <topic>        look something up: a rule, a guide, or a part of Auxid such as String::append\n"
      "  doctor              say what is missing on this computer\n"
      "  version             say which version this is\n"
      "\n"
      "Options of auxid-validator and auxid-migrate, such as --agent, work here too. Settings of the\n"
      "project are in auxid.toml.\n";
} // namespace

auto main(int argc, const char **argv) -> int
{
  const InitLLVM init(argc, argv);
  const std::string command = argc > 1 ? argv[1] : "";
  const Args given(argv + std::min(argc, 2), argv + argc);
  if (command == "--version" || command == "version")
  {
    outs() << "auxid " AUXID_VERSION ", with Clang " CLANG_VERSION_STRING " and libauxid " AUXID_LIBRARY_VERSION
              " (" AUXID_LIBRARY_REF ")\n";
    return 0;
  }
  if (command == "new")
    return cli::make_project(given);
  if (command == "add")
    return cli::add_files(given);
  if (command == "packages")
    return cli::list_packages(given);
  if (command == "update")
    return cli::update(given);
  if (command == "build" || command == "test" || command == "fuzz" || command == "run" || command == "profile")
    return cli::build(command, given);
  if (command == "run-cases" && given.size() == 1) // For the validator, so it is not in the usage.
    return cli::run_cases_in(given[0]);
  if (command == "help" && !given.empty())
    return cli::help(given);
  // The commands above say it themselves. What is after -- belongs to a compiler, and what is after the question of
  // debug to the program.
  const Args asked(given.begin(), command == "debug" ? given.begin() + std::min<std::size_t>(given.size(), 1)
                                                     : std::ranges::find(given, "--"));
  if ((command == "validate" || command == "prove" || command == "report" || command == "explain" ||
       command == "debug" || command == "doctor") &&
      (is_contained(asked, "--help") || is_contained(asked, "-h")))
    return cli::help({"auxid commands"});
  if (command == "doctor")
    return doctor(argv[0]);
  if (command == "debug")
    return debug(given);
  const std::string validator = tool(argv[0], "auxid-validator");
  if (command == "explain")
  {
    Args args = {"explain"};
    args.insert(args.end(), given.begin(), given.end());
    const int code = run(validator, args);
    return code == 127 ? fail(validator + " was not found") : code;
  }
  const char *passed = StringSwitch<const char *>(command)
                           .Case("validate", "check")
                           .Case("prove", "prove")
                           .Case("report", "report")
                           .Default(nullptr);
  if (!passed && command != "migrate" && command != "edit")
  {
    const bool help = command == "help" || command == "--help" || command == "-h";
    if (!help && !command.empty())
    {
      // The closest one, for typing mistakes.
      SmallVector<StringRef> all;
      StringRef(USAGE).split(all, '\n');
      StringRef best;
      unsigned distance = 3;
      for (StringRef l : all)
        if (l.consume_front("  ") && StringRef(command).edit_distance(l.split(' ').first, true, distance) < distance)
        {
          best = l.split(' ').first;
          distance = StringRef(command).edit_distance(best);
        }
      return fail("there is no command '" + Twine(command) + "'. " +
                  (best.empty() ? Twine("'auxid help' lists all of them") : "Did you mean '" + best + "'?"));
    }
    // The names of commands stand out: they are the first word of a line that starts with two spaces.
    SmallVector<StringRef> lines;
    StringRef(USAGE).split(lines, '\n');
    lines.pop_back();
    for (const StringRef l : lines)
    {
      const size_t end = l.starts_with("  ") ? l.find(' ', 2) : 0;
      (help ? outs() : errs()) << paint(Color::Cyan, l.take_front(end), !help) << l.drop_front(end) << "\n";
    }
    return help ? 0 : 2;
  }

  std::string why;
  std::optional<Project> project = read_project(why);
  if (!project)
    return fail(why);
  const std::string migrator = tool(argv[0], "auxid-migrate");
  const fs::path from = fs::current_path();
  std::error_code failed;
  fs::current_path(project->root, failed);
  if (failed)
    return fail("cannot enter " + project->root.string());
  if (command == "edit")
    return cli::edit(*project, validator, given, from, [&](Project &p, const Args &args) {
      return validate(validator, "check", p, args, project->root);
    });
  return passed ? validate(validator, passed, *project, given, from) : migrate(migrator, *project, given);
}
