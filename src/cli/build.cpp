// auxid: compiles, tests and runs projects, with CMake and Ninja.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "build.hpp"

#include "cases.hpp"
#include "database.hpp"
#include "packages.hpp"
#include "paint.hpp"
#include "fuzz.hpp"
#include "profile.hpp"
#include "places.hpp"
#include "system.hpp"
#include "untested.hpp"

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/Regex.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <set>

using namespace llvm;
namespace fs = std::filesystem;
using av::Color, av::paint, av::shorten;

namespace cli
{
  auto print_end(const std::string &log) -> void
  {
    const std::string text = read(log).value_or("");
    SmallVector<StringRef> lines;
    StringRef(text).rtrim().split(lines, '\n');
    // The first error, or else the end.
    size_t from = lines.size() > 40 ? lines.size() - 40 : 0;
    for (size_t i = 0; i < lines.size(); ++i)
      if (lines[i].contains("error: ") || lines[i].starts_with("CMake Error"))
      {
        from = i;
        break;
      }
    // Without what CMake and Ninja say about steps that went well.
    static const Regex step("^\\[ *[0-9]+[/%]");
    for (size_t i = from; i < lines.size() && i < from + 40; ++i)
      if (!step.match(lines[i]))
        errs() << lines[i] << "\n";
  }

  namespace
  {
    // What CMake needs and nobody gave: the compiler of the validator, and Ninja, because of the modules.
    auto add_defaults(Args &args, const Project &p, const char *generator) -> void
    {
      const auto given = [&](StringRef text) {
        return any_of(p.cmake, [&](const std::string &a) { return StringRef(a).contains(text); });
      };
      if (!given("CMAKE_CXX_COMPILER") && !given("--preset") && !given("TOOLCHAIN"))
      {
        const std::string cxx = av::clang();
        args.push_back("-DCMAKE_CXX_COMPILER=" + cxx);
        if (const size_t at = cxx.rfind("clang++"); at != std::string::npos && !given("CMAKE_C_COMPILER"))
          args.push_back("-DCMAKE_C_COMPILER=" + cxx.substr(0, at) + "clang" + cxx.substr(at + 7));
      }
      if (!given("-G") && !given("--preset"))
        args.insert(args.end(), {"-G", generator});
      args.insert(args.end(), p.cmake.begin(), p.cmake.end());
    }
  } // namespace

  auto prepare(Project &p, bool quiet) -> bool
  {
    if (!p.build.empty())
    {
      std::string why;
      if (!av::compiled_files(p.build, why).empty())
        return true;
      fail(why);
      return false;
    }
    if (!fs::exists("CMakeLists.txt"))
    {
      fail("there is no CMakeLists.txt in " + p.root.string() + ". With another build system, make a build directory " +
           "with a compile_commands.json, and name it as 'directory' in [build] in " + PROJECT_FILE);
      return false;
    }
    p.build = "out/auxid";
    const std::string dir = fs::absolute(p.build).generic_string();
    const std::string log = dir + "/auxid.log";
    Args args = {"-S",
                 ".",
                 "-B",
                 p.build,
                 "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
                 "-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=" + dir + "/auxid.cmake"};
    add_defaults(args, p, "Ninja");
    if (!any_of(args, [](StringRef a) { return a.contains("CMAKE_BUILD_TYPE") || a.contains("--preset"); }))
      args.push_back("-DCMAKE_BUILD_TYPE=Release");

    std::string wanted;
    for (const std::string &a : args)
      wanted += a + "\n";
    const bool known = read(dir + "/auxid.txt") == wanted && fs::exists(dir + "/compile_commands.json");
    if (!known)
    {
      if (!write(dir + "/auxid.cmake", "# Written by auxid. Keeps the lifetimes in compiled modules.\n"
                                       "add_compile_definitions(__auxid_validator__)\n"
                                       "set(AUXID_VALIDATING ON)\n"))
      {
        fail("cannot write to " + dir);
        return false;
      }
      args.push_back("--fresh");
      if (const int code = run_shown("configuring " + p.build, "cmake", args, log); code != 0)
      {
        if (code == 127)
          fail("CMake was not found");
        else
        {
          print_end(log);
          fail("the project could not be configured. Settings for CMake go to 'cmake' in [build] in " +
               Twine(PROJECT_FILE));
        }
        return false;
      }
      if (!write(dir + "/auxid.txt", wanted))
        return false;
    }
    if (run_shown("building " + p.build, "cmake", {"--build", p.build}, log) != 0)
    {
      if (quiet)
        return false;
      print_end(log);
      fail("the project does not build, so it cannot be checked");
      return false;
    }
    return true;
  }

  // ---- build, test and run

  namespace
  {
    // For a person at a terminal, the progress. Otherwise nothing, because these are not what was asked for.
    auto run_quietly(const std::string &what, const std::string &program, const Args &args, const std::string &log)
        -> int
    {
      return av::Progress::is_shown() ? run_shown(what, program, args, log) : run(program, args, log);
    }

    auto usage(raw_ostream &out) -> int
    {
      out << "usage: auxid build [targets] [options]\n"
             "       auxid test [name] [options]\n"
             "       auxid fuzz [program] [options]\n"
             "       auxid run [program] [options] [-- arguments]\n"
             "       auxid profile [program] [options] [-- arguments]\n\n"
             "All of them compile what has changed. The default is a debug build, and an optimized one for profile.\n\n"
             "Options:\n"
             "  --release           with optimization\n"
             "  --target=<system>   for another system, such as arm64-linux. It needs a preset that ends like that\n"
             "  --preset=<name>     this preset of CMake\n"
             "  --agent             one line for each problem, and nothing else that is not needed\n"
             "Only for test:\n"
             "  --untested          also say which code no test ran\n"
             "  --untested=<commit> only what has changed since this commit\n"
             "Only for fuzz, which changes the inputs of the cases in tests/cases, and looks for crashes and the "
             "like:\n"
             "  --against=<command> another program, which has to print the same, such as 'python3 tests/slow.py'\n"
             "  --seconds=<number>  search this long. The default is 20\n"
             "  --seed=<number>     other inputs\n"
             "Only for profile:\n"
             "  --memory            where it allocates, and not where it spends its time\n"
             "  --seconds=<number>  end the program after that. Ctrl+C does it too\n"
             "  --top=<number>      show this many functions and lines. The default is 10\n";
      return &out == &errs() ? 2 : 0;
    }

    struct Wanted
    {
      std::string preset;
      std::string target;
      bool release = false;
      bool agent = false;
      Args names;
      std::string profile; // "time" or "memory". It has a build directory of its own, because it needs other settings.
      ProfileOptions how;
      FuzzOptions fuzz;
      UntestedOptions untested; // It has a build directory of its own too.
      Args rest;                // After --
    };

    struct Tree
    {
      fs::path dir;
      std::string config; // Empty if it only has one.
    };

    // The systems that a preset for this computer can be named after. The first that exists is taken.
    auto this_system() -> Args
    {
      const Triple triple(sys::getProcessTriple());
      const std::string cpu = triple.getArch() == Triple::aarch64 ? "arm64" : "x64";
      if (triple.isOSDarwin())
        return {cpu + "-darwin"};
      if (triple.isOSWindows())
        return {cpu + "-windows-clang"};
      return cpu == "arm64" ? Args{"arm64-linux-native", "arm64-linux"} : Args{"x64-linux"};
    }

    // Empty if the project has no presets. If it has, but none fits, `why` says so.
    auto find_preset(const Wanted &w, std::string &why) -> std::string
    {
      if (!w.preset.empty())
        return w.preset;
      if (!fs::exists("CMakePresets.json") && !fs::exists("CMakeUserPresets.json"))
      {
        if (!w.target.empty())
          why = "--target needs a CMakePresets.json with a preset for " + w.target;
        return "";
      }
      const std::string log = fs::absolute("out/auxid-build/presets.log").string();
      const int code = run("cmake", {"--list-presets"}, log);
      const std::string text = read(log).value_or("");
      Args names;
      SmallVector<StringRef> lines;
      StringRef(text).split(lines, '\n');
      for (const StringRef l : lines)
        if (l.starts_with("  \""))
          names.push_back(l.drop_front(3).split('"').first.str());
      const Args systems = w.target.empty() ? this_system() : Args{w.target};
      for (const std::string &s : systems)
        for (const std::string &n : names) // The project's own come before those of libraries.
          if (n == s || StringRef(n).ends_with("-" + s))
            return n;
      if (code == 127)
        why = "CMake was not found. 'auxid doctor' says what is needed";
      else if (code != 0)
      {
        // It says what is wrong, and then where.
        const size_t at = text.find("CMake Error: ");
        why = "CMake cannot read the presets: " +
              StringRef(at == std::string::npos ? text : text.substr(at + 13)).trim().str();
      }
      else if (!w.target.empty())
        why = "there is no preset for " + w.target + ". 'cmake --list-presets' lists all of them";
      return ""; // They may only be for other things, such as packages.
    }

    // ---- What went wrong

    // Without the steps and commands of Ninja, which can be very long.
    auto without_steps(StringRef text) -> std::vector<StringRef>
    {
      static const Regex step("^\\[ *[0-9]+/[0-9]+\\] ");
      SmallVector<StringRef> lines;
      text.split(lines, '\n');
      std::vector<StringRef> kept;
      bool command = false; // The line after FAILED.
      for (const StringRef raw : lines)
      {
        const StringRef l = raw.rtrim();
        if (command)
        {
          command = false;
          continue;
        }
        if (l.starts_with("FAILED: "))
        {
          command = true;
          continue;
        }
        if (step.match(l) || l.starts_with("ninja: ") || l.starts_with("-- ") || (l.empty() && kept.empty()))
          continue;
        kept.push_back(l);
      }
      while (!kept.empty() && kept.back().empty())
        kept.pop_back();
      return kept;
    }

    // Prints what the compiler said, with paths from here. The number of errors that it could tell apart.
    auto print_problems(const Project &p, const fs::path &from, const std::string &text, bool failed, bool agent)
        -> size_t
    {
      static const Regex place("^(.+):([0-9]+):([0-9]+): (fatal error|error|warning|note): (.*)$");
      const auto name_of = [&](StringRef file) -> std::string {
        const fs::path full = fs::path(file.str()).is_absolute() ? fs::path(file.str()) : p.root / file.str();
        const std::string near = full.lexically_normal().lexically_relative(from).generic_string();
        return near.empty() || StringRef(near).starts_with("../../..") ? full.generic_string() : near;
      };
      raw_ostream &out = agent ? outs() : errs();
      std::set<std::string> said; // A header is compiled many times.
      size_t errors = 0;
      size_t shown = 0;
      size_t left_out = 0;
      bool printing = false;
      constexpr size_t MOST = 30;
      const std::vector<StringRef> lines = without_steps(text);
      for (const StringRef l : lines)
      {
        SmallVector<StringRef> m;
        if (!place.match(l, &m))
        {
          // The code with the place, for people.
          static const Regex summary("^[0-9]+ (error|warning)s?( and [0-9]+ (error|warning)s?)? generated");
          if (printing && !agent && !summary.match(l) && !l.starts_with("In file included from") &&
              !l.starts_with("In module "))
            out << l << "\n";
          continue;
        }
        const bool error = m[4].ends_with("error");
        const bool note = m[4] == "note";
        const std::string file = name_of(m[1]);
        const std::string inside =
            shorten((fs::path(m[1].str()).is_absolute() ? fs::path(m[1].str()) : p.root / m[1].str()).string());
        // Nobody here can change a warning of another library.
        if (!note)
          printing = error || !(av::is_in(inside, p.exclude) || av::is_in(inside, p.believe));
        if (note ? (!printing || (agent && shown > MOST)) : !said.insert(l.str()).second)
        {
          printing = note && printing;
          continue;
        }
        if (!printing)
          continue;
        errors += error;
        if (!note && ++shown > MOST)
        {
          ++left_out;
          printing = false;
          continue;
        }
        const std::string at = file + ":" + m[2].str() + ":" + m[3].str();
        if (agent)
          out << (note ? "  " : "") << at << " " << (error ? "error" : m[4].str()) << ": " << m[5] << "\n";
        else
          out << at << ": "
              << paint(error  ? Color::Red
                       : note ? Color::Dim
                              : Color::Yellow,
                       m[4], true)
              << ": " << paint(Color::Bold, m[5], true) << "\n";
      }
      if (left_out != 0)
        out << "and " << left_out << " more\n";
      // The linker and CMake have no such lines.
      if (failed && errors == 0)
      {
        size_t from_line = lines.size() > 40 ? lines.size() - 40 : 0;
        for (size_t i = 0; i < lines.size(); ++i)
          if (lines[i].contains("error: ") || lines[i].starts_with("CMake Error") ||
              lines[i].contains("ndefined symbol") || lines[i].contains("undefined reference"))
          {
            from_line = i;
            break;
          }
        for (size_t i = from_line; i < lines.size() && i < from_line + 40; ++i)
          if (!lines[i].empty() || !agent)
            out << lines[i] << "\n";
      }
      return errors;
    }

    // ---- The build directory

    auto ask_cmake(const fs::path &dir) -> bool
    {
      return write(dir / ".cmake/api/v1/query/codemodel-v2", "");
    }

    // The newest answer of CMake about its targets.
    auto model_of(const fs::path &dir) -> std::optional<json::Object>
    {
      std::error_code failed;
      std::string newest;
      const fs::path reply = dir / ".cmake/api/v1/reply";
      for (const auto &e : fs::directory_iterator(reply, failed))
        if (StringRef(e.path().filename().string()).starts_with("index-"))
          newest = std::max(newest, e.path().string());
      auto index = json::parse(read(newest).value_or(""));
      if (!index)
      {
        consumeError(index.takeError());
        return std::nullopt;
      }
      const json::Object *o = index->getAsObject();
      const json::Array *objects = o ? o->getArray("objects") : nullptr;
      for (const json::Value &v : objects ? *objects : json::Array())
        if (const json::Object *x = v.getAsObject(); x && x->getString("kind") == StringRef("codemodel"))
        {
          auto model = json::parse(read((reply / x->getString("jsonFile").value_or("").str()).string()).value_or(""));
          if (!model)
          {
            consumeError(model.takeError());
            return std::nullopt;
          }
          if (json::Object *found = model->getAsObject())
            return std::move(*found);
        }
      return std::nullopt;
    }

    // The programs of the project, without those of its libraries.
    auto programs(const Project &p, const Tree &tree) -> std::vector<Program>
    {
      std::vector<Program> all;
      const auto model = model_of(tree.dir);
      const json::Array *configs = model ? model->getArray("configurations") : nullptr;
      for (const json::Value &v : configs ? *configs : json::Array())
      {
        const json::Object *c = v.getAsObject();
        if (!c || (!tree.config.empty() && c->getString("name") != StringRef(tree.config)))
          continue;
        const json::Array *targets = c->getArray("targets");
        for (const json::Value &t : targets ? *targets : json::Array())
        {
          const json::Object *ref = t.getAsObject();
          auto text = json::parse(
              read((tree.dir / ".cmake/api/v1/reply" / (ref ? ref->getString("jsonFile").value_or("") : "").str())
                       .string())
                  .value_or(""));
          if (!text)
          {
            consumeError(text.takeError());
            continue;
          }
          const json::Object *target = text->getAsObject();
          if (!target || target->getString("type") != StringRef("EXECUTABLE"))
            continue;
          const json::Object *paths = target->getObject("paths");
          const std::string source = paths ? paths->getString("source").value_or("").str() : "";
          if (fs::path(source).is_absolute() || av::is_in(source + "/", p.exclude) ||
              av::is_in(source + "/", p.believe))
            continue;
          const json::Array *artifacts = target->getArray("artifacts");
          const json::Object *first = artifacts && !artifacts->empty() ? (*artifacts)[0].getAsObject() : nullptr;
          if (first)
            all.push_back({target->getString("name").value_or("").str(),
                           (tree.dir / first->getString("path").value_or("").str()).lexically_normal()});
        }
        break;
      }
      return all;
    }

    // Configures it if that was not done yet. After that, Ninja does it by itself when a CMakeLists.txt changes.
    auto configure(const Project &p, const Wanted &w, const fs::path &from) -> std::optional<Tree>
    {
      const auto config_of = [&](const fs::path &dir) -> std::string {
        const std::string cache = read((dir / "CMakeCache.txt").string()).value_or("");
        return StringRef(cache).contains("\nCMAKE_CONFIGURATION_TYPES:") ? (w.release ? "Release" : "Debug") : "";
      };
      if (!p.build.empty())
      {
        if (w.untested.wanted)
        {
          fail("'directory' in [build] in " + Twine(PROJECT_FILE) +
               " says which build directory it is, but --untested needs another one");
          return std::nullopt;
        }
        if (!w.preset.empty() || !w.target.empty())
        {
          fail("'directory' in [build] in " + Twine(PROJECT_FILE) +
               " says which build directory it is, so there is no choice");
          return std::nullopt;
        }
        if (!fs::exists(fs::path(p.build) / "CMakeCache.txt"))
        {
          fail(p.build + ", the 'directory' in [build], was not made by CMake. Only CMake projects can be built here");
          return std::nullopt;
        }
        const Tree tree{fs::absolute(p.build), config_of(p.build)};
        if (!model_of(tree.dir) && ask_cmake(tree.dir))
          run("cmake", {tree.dir.string()}, (tree.dir / "auxid.log").string());
        return tree;
      }
      if (!fs::exists("CMakeLists.txt"))
      {
        fail("there is no CMakeLists.txt in " + p.root.string());
        return std::nullopt;
      }
      std::string why;
      const bool own = any_of(p.cmake, [](const std::string &a) { return StringRef(a).starts_with("--preset"); });
      const std::string preset = own ? "" : find_preset(w, why);
      if (!why.empty())
      {
        fail(why);
        return std::nullopt;
      }
      Args args;
      if (!preset.empty())
      {
        args = {"--preset", preset};
        // Its compiler can have another name on this computer, such as clang++-23.
        if (w.preset.empty() && w.target.empty())
        {
          Project plain;
          add_defaults(args, plain, "");
          args.resize(args.size() - 2); // The generator is the one of the preset.
        }
        args.insert(args.end(), p.cmake.begin(), p.cmake.end());
      }
      else
      {
        args = {"-S", "."};
        if (!own)
          args.insert(args.end(), {"-B", "out/build/auxid"});
        add_defaults(args, p, "Ninja Multi-Config");
      }
      const std::string name = (preset.empty() ? "auxid" : preset) + (w.untested.wanted   ? "-untested"
                                                                      : w.profile.empty() ? ""
                                                                                          : "-profile-" + w.profile);
      if (w.untested.wanted)
      {
        const fs::path settings = fs::absolute("out/auxid-build/untested.cmake");
        if (!write(settings, "# Written by auxid test --untested.\n" + untested_settings()))
        {
          fail("cannot write to " + settings.string());
          return std::nullopt;
        }
        args.insert(args.end(),
                    {"-B", "out/build/" + name, "-DCMAKE_BUILD_TYPE=" + std::string(w.release ? "Release" : "Debug"),
                     "-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=" + settings.generic_string()});
      }
      if (!w.profile.empty())
      {
        const fs::path settings = fs::absolute("out/auxid-profile/" + w.profile + ".cmake");
        // Lines need debug info. Auxid's own allocator does not call malloc, so its allocations could not be counted.
        if (!write(settings,
                   "# Written by auxid profile.\nadd_compile_options(-g)\n" +
                       std::string(w.how.memory ? "set(AUXID_USE_SYSTEM_MALLOC ON CACHE BOOL \"\" FORCE)\n" : "")))
        {
          fail("cannot write to " + settings.string());
          return std::nullopt;
        }
        args.insert(args.end(), {"-B", "out/build/" + name, "-DCMAKE_BUILD_TYPE=Release",
                                 "-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=" + settings.generic_string()});
      }
      const std::string known =
          "out/auxid-build/" + name + ".txt"; // The arguments, and the directory on the last line.
      const std::string log = fs::absolute("out/auxid-build/" + name + ".log").string();
      const std::string wanted = join(args, "\n") + "\n";
      const std::string before = read(known).value_or("");
      if (StringRef(before).starts_with(wanted))
      {
        const fs::path dir = StringRef(before).drop_front(wanted.size()).trim().str();
        if (!dir.empty() && fs::exists(dir / "CMakeCache.txt") && model_of(dir))
          return Tree{dir, config_of(dir)};
      }
      // Where it will be is only known after CMake has read the preset, so it is asked about its targets afterwards.
      const int code = run_quietly("configuring " + name, "cmake", args, log);
      const std::string text = read(log).value_or("");
      const StringRef made =
          StringRef(text).rsplit("Build files have been written to: ").second.split('\n').first.trim();
      if (code != 0 || made.empty())
      {
        if (code == 127)
          fail("CMake was not found. 'auxid doctor' says what is needed");
        else
        {
          print_problems(p, from, text, true, w.agent);
          fail("the project could not be configured. Settings for CMake go to 'cmake' in [build] in " +
               Twine(PROJECT_FILE));
        }
        return std::nullopt;
      }
      const fs::path dir = made.str();
      if (!ask_cmake(dir) || run("cmake", {dir.string()}, log) != 0 || !write(known, wanted + dir.string() + "\n"))
      {
        fail("cannot write to " + dir.string());
        return std::nullopt;
      }
      return Tree{dir, config_of(dir)};
    }

    auto near(const fs::path &file, const fs::path &from) -> std::string
    {
      const std::string s = file.lexically_relative(from).generic_string();
      return s.empty() || StringRef(s).starts_with("../../..") ? file.generic_string() : s;
    }

    // 0, or the exit code of `auxid build`.
    auto compile(const Project &p, const Wanted &w, const Tree &tree, const Args &targets, const fs::path &from) -> int
    {
      const std::string log = (tree.dir / "auxid.log").string();
      Args args = {"--build", tree.dir.string()};
      if (!tree.config.empty())
        args.insert(args.end(), {"--config", tree.config});
      if (!targets.empty())
      {
        args.push_back("--target");
        args.insert(args.end(), targets.begin(), targets.end());
      }
      const std::string cache = read((tree.dir / "CMakeCache.txt").string()).value_or("");
      if (StringRef(cache).contains("CMAKE_GENERATOR:INTERNAL=Ninja"))
        args.insert(args.end(), {"--", "-k", "0"}); // Everything that is wrong, and not only the first file.
      const int code = run_quietly("building", "cmake", args, log);
      if (code == 127)
        return fail("CMake was not found. 'auxid doctor' says what is needed");
      const size_t errors = print_problems(p, from, read(log).value_or(""), code != 0, w.agent);
      if (code == 0)
        return 0;
      const std::string count = errors == 0 ? "" : ", " + std::to_string(errors) + (errors == 1 ? " error" : " errors");
      (w.agent ? outs() : errs()) << (w.agent ? "build: FAILED"
                                              : paint(Color::Red, "FAILED", true) + ": it does not compile")
                                  << count << "\n";
      return 1;
    }

    // Without the codes for colors, which mean nothing in a file or to an agent.
    auto without_colors(StringRef text) -> std::string
    {
      std::string out;
      for (size_t i = 0; i < text.size(); ++i)
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[')
          for (i += 2; i < text.size() && !isAlpha(text[i]); ++i)
            ;
        else
          out += text[i];
      return out;
    }

    struct Test
    {
      std::string name;
      std::string how; // What CTest says about it, or empty if it passed.
      std::vector<std::string> lines;
    };

    // The tests in a program that uses auxid.test: how many ran, and what the bad ones say.
    struct Inside
    {
      bool is_auxid = false;
      size_t ran = 0;
      size_t failed = 0;
      std::vector<std::string> lines;
    };

    auto look_inside(const Test &t) -> Inside
    {
      static const Regex block("^Testing \\[(.*)\\]\\.\\.\\.$");
      static const Regex test("^  Testing (.*)\\.\\.\\.$");
      static const Regex count("^Ran ([0-9]+) test\\(s\\)");
      Inside in;
      std::vector<std::string> now; // What the test that runs has printed.
      std::string scope;
      std::string name;
      // At the end of each test. Older versions of Auxid do not say which one failed, only what was wrong.
      const auto end = [&](bool failed) {
        if (failed || any_of(now, [](const std::string &l) { return StringRef(l).ends_with("... FAILED"); }))
        {
          ++in.failed;
          in.lines.push_back("failed " + scope + "::" + name);
          in.lines.insert(in.lines.end(), now.begin(), now.end());
        }
        now.clear();
      };
      for (const std::string &l : t.lines)
      {
        SmallVector<StringRef> m;
        in.is_auxid |= StringRef(l).starts_with("[AUTest]");
        if (block.match(l, &m))
        {
          end(false);
          scope = m[1].str();
        }
        else if (test.match(l, &m))
        {
          end(false);
          name = m[1].str();
        }
        else if (StringRef(l).starts_with("  FAILED: "))
          end(true);
        else if (StringRef(l).starts_with("-------"))
          end(false);
        else if (count.match(l, &m))
          m[1].getAsInteger(10, in.ran);
        else if (!StringRef(l).trim().empty())
          now.push_back(l);
      }
      // A crash in the middle: then the end is what matters.
      if (in.is_auxid && in.ran == 0 && !t.how.empty() && !name.empty())
      {
        in.lines.push_back("in " + scope + "::" + name);
        in.lines.insert(in.lines.end(), now.begin(), now.end());
      }
      return in;
    }

    // The programs that `auxid run` can mean: the one that is named, or the one like the project, or all that are not
    // for tests.
    auto fitting(const Project &p, const Wanted &w, const std::vector<Program> &all) -> std::vector<Program>
    {
      std::vector<Program> fits;
      for (const Program &x : all)
        if (w.names.empty() ? x.name == p.name : x.name == w.names[0])
          fits.push_back(x);
      if (fits.empty() && w.names.empty())
        for (const Program &x : all)
          if (x.name != "TestSuite")
            fits.push_back(x);
      return fits;
    }

    auto run_tests(const Project &p, const Wanted &w, const Tree &tree) -> int
    {
      const std::vector<Program> all = programs(p, tree);
      const std::vector<Program> fits = fitting(p, Wanted(), all);
      Cases cases;
      if (w.target.empty())
        cases = run_cases(all, fits.size() == 1 ? fits.data() : nullptr, w.names);
      if (cases.broken)
        return 2;
      const std::string log = (tree.dir / "auxid-test.log").string();
      Args args = {"--test-dir", tree.dir.string(), "--verbose", "--no-tests=error"};
      if (!tree.config.empty())
        args.insert(args.end(), {"-C", tree.config});
      args.insert(args.end(), w.rest.begin(), w.rest.end());
      // A name is the one of a test of CTest, or is in a program that uses auxid.test.
      bool inside = false;
      if (!w.names.empty())
      {
        Args list = args;
        list.insert(list.end(), {"-N", "-R", join(w.names, "|")});
        inside = StringRef(output_of("ctest", list)).contains("Total Tests: 0");
        const auto framework = read("libauxid/src/cpp/auxid-test.cpp");
        if (inside && framework && !StringRef(*framework).contains("AUXID_TEST"))
          return fail("the Auxid of this project cannot choose tests yet. That needs version 0.11.0 or newer. " +
                      Twine("Without a name, all tests run"));
        if (inside)
          av::set_env("AUXID_TEST", join(w.names, ","));
        else
          args.insert(args.end(), {"-R", join(w.names, "|")});
      }
      const int code = run_quietly("testing", "ctest", args, log);
      if (code == 127)
        return fail("ctest was not found. It belongs to CMake");
      const std::string text = without_colors(read(log).value_or(""));
      static const Regex printed("^ *[0-9]+: ?(.*)$");
      static const Regex ended("^ *[0-9]+/[0-9]+ Test +#[0-9]+: ([^ ]+) [ .]*(.*[^ ]) +[0-9.]+ sec");
      std::vector<Test> tests;
      Args skipped;
      Test now;
      SmallVector<StringRef> lines;
      StringRef(text).split(lines, '\n');
      for (const StringRef l : lines)
      {
        SmallVector<StringRef> m;
        if (ended.match(l, &m))
        {
          now.name = m[1].str();
          now.how = m[2].trim() == "Passed" ? "" : m[2].trim("* ").str();
          if (StringRef(now.how).contains("(Disabled)") || StringRef(now.how).starts_with("Skipped"))
            skipped.push_back(now.name);
          else
            tests.push_back(std::move(now));
          now = Test();
        }
        else if (printed.match(l, &m) && !m[1].starts_with("Test command: ") &&
                 !m[1].starts_with("Working Directory: ") && !m[1].starts_with("Test timeout computed to be: "))
          now.lines.push_back(m[1].str());
      }
      size_t ran = cases.ran;
      size_t failed = cases.failed;
      for (const Test &t : tests)
      {
        const Inside in = look_inside(t);
        if (inside && (!in.is_auxid || (in.ran == 0 && t.how.empty())))
          continue; // Nothing with this name is in it.
        ran += std::max<size_t>(in.ran, 1);
        if (t.how.empty())
          continue;
        failed += std::max<size_t>(in.failed, 1);
        const std::vector<std::string> &shown = in.lines.empty() ? t.lines : in.lines;
        if (in.failed == 0)
          outs() << paint(Color::Red, "failed") << " " << t.name << ": " << t.how << "\n";
        // Everything of a test that says much is in the log.
        constexpr size_t MOST = 60;
        const size_t from = in.lines.empty() && shown.size() > MOST ? shown.size() - MOST : 0;
        for (size_t i = from; i < shown.size() && i < from + MOST; ++i)
          if (StringRef l = shown[i]; l.consume_front("failed "))
            outs() << paint(Color::Red, "failed") << " " << l << "\n";
          else
            outs() << (in.lines.empty() ? "  " : "") << shown[i] << "\n";
        if (shown.size() > MOST)
          outs() << "  more is in " << near(log, fs::current_path()) << "\n";
      }
      if (ran == 0)
      {
        if (tests.empty() && !StringRef(text).contains("No tests were found") && code != 0)
        {
          outs() << text;
          return fail("the tests could not run");
        }
        return fail(w.names.empty() ? "there are no tests. 'auxid add test <name>' makes one"
                                    : "there is no test with '" + join(w.names, "' or '") + "' in its name");
      }
      if (!skipped.empty()) // Nobody should think that they passed.
        outs() << "not run: " << join(skipped, ", ") << "\n";
      // Unit tests alone say little about what a program prints.
      if (w.agent && !fits.empty() && cases.written == 0 && w.target.empty() && w.names.empty())
        outs() << paint(Color::Yellow, "warning") << ": nothing in " << CASES << " says what " << fits[0].name
               << " should print. 'auxid help cases' shows how\n";
      const bool ok = failed == 0;
      outs() << (w.agent ? std::string("tests: ") + (ok ? "PASSED, " : "FAILED, ")
                         : paint(ok ? Color::Green : Color::Red, ok ? "PASSED" : "FAILED") + ": ")
             << ran - std::min(failed, ran) << " passed, " << failed << " failed\n";
      return ok ? 0 : 1;
    }

    auto run_program(const Wanted &w, const Program &program, const fs::path &from) -> int
    {
      std::error_code failed;
      fs::current_path(from, failed);
      const std::string file = program.file.string();
      std::vector<StringRef> args = {file};
      args.insert(args.end(), w.rest.begin(), w.rest.end());
      outs().flush();
      std::string why;
      const int code = sys::ExecuteAndWait(file, args, std::nullopt, {}, 0, 0, &why);
      if (code >= 0)
        return code;
      if (code == -1)
        return fail("cannot start " + near(program.file, from) + ": " + why);
      errs() << paint(Color::Red, "auxid: ", true) << program.name << " crashed" << (why.empty() ? "" : ": " + why);
#if !defined(_WIN32) // 'auxid debug' does not work there yet.
      errs() << ". To find out where: auxid debug why " << near(program.file, from);
      for (const std::string &a : w.rest)
        errs() << " " << a;
#endif
      errs() << "\n";
      return 134;
    }
  } // namespace

  auto build(const std::string &command, const Args &given) -> int
  {
    Wanted w;
    w.release = command == "profile";
    for (size_t i = 0; i < given.size(); ++i)
    {
      StringRef a = given[i];
      if (a == "--")
      {
        w.rest.assign(given.begin() + static_cast<long>(i) + 1, given.end());
        break;
      }
      if (a == "--help" || a == "-h")
        return usage(outs());
      if (a == "--release" || a == "--debug")
        w.release = a == "--release";
      else if (a == "--agent")
        w.agent = true;
      else if (command == "profile" && a == "--memory")
        w.how.memory = true;
      else if (command == "profile" && a.consume_front("--seconds="))
      {
        if (a.getAsInteger(10, w.how.seconds) || w.how.seconds == 0)
          return usage(errs());
      }
      else if (command == "profile" && a.consume_front("--top="))
      {
        if (a.getAsInteger(10, w.how.most) || w.how.most == 0)
          return usage(errs());
      }
      else if (command == "fuzz" && a.consume_front("--against="))
        w.fuzz.against = a.str();
      else if (command == "fuzz" && (a.starts_with("--seconds=") || a.starts_with("--seed=")))
      {
        if (a.split('=').second.getAsInteger(10, a.starts_with("--seed=") ? w.fuzz.seed : w.fuzz.seconds))
          return usage(errs());
      }
      else if (command == "test" && (a == "--untested" || a.starts_with("--untested=")))
      {
        w.untested.wanted = true;
        w.untested.since = a.split('=').second.str();
      }
      else if (a.consume_front("--target="))
        w.target = a.str();
      else if (a.consume_front("--preset="))
        w.preset = a.str();
      else if (a.starts_with("-"))
      {
        errs() << "auxid: there is no option '" << a << "' here"
               << (command == "run" || command == "profile" ? ". The arguments of the program come after --" : "")
               << "\n\n";
        return usage(errs());
      }
      else
        w.names.push_back(a.str());
    }
    if (command == "profile")
    {
      w.profile = w.how.memory ? "memory" : "time";
      w.how.agent = w.agent;
    }
    w.fuzz.agent = w.agent;
    const bool runs = command == "run" || command == "profile" || command == "fuzz";
    if ((runs && w.names.size() > 1) || (command == "build" && !w.rest.empty()))
      return usage(errs());

    std::string why;
    const auto p = read_project(why);
    if (!p)
      return fail(why);
    const fs::path from = fs::current_path();
    std::error_code failed;
    fs::current_path(p->root, failed);
    if (failed)
      return fail("cannot enter " + p->root.string());
    if (const std::string wrong = check_packages(*p); !wrong.empty())
      return fail(wrong);
    const auto tree = configure(*p, w, from);
    if (!tree)
      return 2;

    if (runs)
    {
      // A changed CMakeLists.txt can have other programs. What is wrong with it, compile() says.
      Args refresh = {"--build", tree->dir.string(), "--target", "build.ninja"};
      if (!tree->config.empty())
        refresh.insert(refresh.end(), {"--config", tree->config});
      const std::string cache = read((tree->dir / "CMakeCache.txt").string()).value_or("");
      if (StringRef(cache).contains("CMAKE_GENERATOR:INTERNAL=Ninja"))
        run("cmake", refresh, (tree->dir / "auxid.log").string());
      const std::vector<Program> all = programs(*p, *tree);
      std::string names;
      for (const Program &x : all)
        names += (names.empty() ? "" : ", ") + x.name;
      std::vector<Program> fits = fitting(*p, w, all);
      // The tests of a library are slow for the same reasons as what uses it.
      if (command == "profile" && w.names.empty() && all.size() == 1)
        fits = all;
      if (fits.size() != 1)
      {
        if (all.empty())
          return fail("this project has no program to run. 'auxid test' runs the tests of a library");
        const std::string one = w.names.empty() ? "which program?" : "there is no program '" + w.names[0] + "'.";
        return fail(one + " There are " + names + ". 'auxid " + command + " <name>' starts one");
      }
      if (const int code = compile(*p, w, *tree, {fits[0].name}, from); code != 0)
        return code;
      if (command == "fuzz")
        return fuzz(fits[0], w.fuzz);
      return command == "run" ? run_program(w, fits[0], from) : profile(*p, fits[0].file, w.rest, w.how, from);
    }
    if (const int code = compile(*p, w, *tree, command == "build" ? w.names : Args(), from); code != 0)
      return code;
    if (command == "test" && w.untested.wanted)
    {
      if (!start_counting(tree->dir))
        return fail("cannot write to " + tree->dir.string());
      const int code = run_tests(*p, w, *tree);
      return code == 2 ? code : std::max(code, show_untested(*p, programs(*p, *tree), tree->dir, w.untested));
    }
    if (command == "test")
      return run_tests(*p, w, *tree);
    outs() << (w.agent ? "build: PASSED" : paint(Color::Green, "built")) << "\n";
    for (const Program &x : programs(*p, *tree))
      if (fs::exists(x.file) && (w.names.empty() || is_contained(w.names, x.name)))
        outs() << "  " << near(x.file, from) << "\n";
    return 0;
  }

  auto run_cases_in(const std::string &folder) -> int
  {
    std::string why;
    const auto p = read_project(why);
    if (!p)
      return fail(why);
    std::error_code failed;
    fs::current_path(p->root, failed);
    const std::string cache = read((fs::path(folder) / "CMakeCache.txt").string()).value_or("");
    const Tree tree{folder, StringRef(cache).contains("\nCMAKE_CONFIGURATION_TYPES:") ? "Debug" : ""};
    const std::vector<Program> all = programs(*p, tree);
    const std::vector<Program> fits = fitting(*p, Wanted(), all);
    // Programs are several times slower with sanitizers.
    const Cases cases = run_cases(all, fits.size() == 1 ? fits.data() : nullptr, {}, 100);
    outs() << "cases: " << cases.ran << " ran, " << cases.failed << " failed\n";
    return cases.broken ? 2 : cases.failed != 0 ? 1 : 0;
  }
} // namespace cli
