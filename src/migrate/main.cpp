// auxid-migrate: how far a codebase is from Strict, what to do first, and a baseline so that it only gets better.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// Runs the validator on every file as if it were Strict, many at a time, and puts the results together. It only says
// what keeps the code from being checked. How the code looks is the business of its authors, so nothing here is about
// style.

#include "database.hpp"
#include "fix.hpp"
#include "paint.hpp"
#include "remove.hpp"
#include "rules.hpp"
#include "system.hpp"

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/InitLLVM.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/Regex.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using namespace llvm;
namespace fs = std::filesystem;
using av::shorten;

static cl::OptionCategory g_category("auxid-migrate");
static cl::list<std::string> g_paths(cl::Positional, cl::desc("[files or folders to count]"), cl::cat(g_category));
static cl::opt<std::string> g_build("p", cl::desc("Build directory with compile_commands.json (default: build)"),
                                    cl::init("build"), cl::cat(g_category));
static cl::list<std::string> g_exclude("exclude", cl::desc("Files or folders of other libraries"), cl::cat(g_category));
static cl::list<std::string> g_believe(
    "believe", cl::desc("Files or folders of libraries that are checked in a project of their own"),
    cl::cat(g_category));
static cl::opt<std::string> g_baseline("baseline", cl::desc("The baseline file (default: auxid-baseline.json)"),
                                       cl::init("auxid-baseline.json"), cl::cat(g_category));
static cl::opt<bool> g_accept("accept-new", cl::desc("Let 'baseline' add problems to a baseline that exists"),
                              cl::cat(g_category));
static cl::opt<bool> g_write("write", cl::desc("Let 'fix' and 'remove' change the files"), cl::cat(g_category));
static cl::opt<bool> g_json("json", cl::desc("Print the report as JSON"), cl::cat(g_category));
static cl::opt<bool> g_agent(
    "agent", cl::desc("Print 'report' and 'check' for AI agents: the next files, and every place in them"),
    cl::cat(g_category));
static cl::opt<unsigned> g_limit("limit", cl::desc("How many lines of each list to print, or 0 for all (default: 15)"),
                                 cl::init(15), cl::cat(g_category));
static cl::opt<unsigned> g_jobs("j", cl::desc("How many files to read at once (default: one for each core)"),
                                cl::init(0), cl::cat(g_category));
static cl::opt<std::string> g_validator("validator",
                                        cl::desc("The validator to use (default: the one next to this program)"),
                                        cl::cat(g_category));
static bool g_from_baseline = false; // Whether g_paths is what the baseline says.

namespace
{
  // ---- What the validator says

  // Whose move it is.
  enum Side
  {
    Code,      // The project can change its own code.
    Outside,   // Other libraries: one wrapper with trusted code solves it for every caller.
    Std,       // Something in the standard library that the validator does not know.
    Validator, // Something in C++ that the validator cannot check yet.
    SIDES,
  };

  constexpr const char *SIDE_NAMES[SIDES] = {"your own code", "calls to other libraries",
                                             "library functions that the validator does not know, from C++ or C",
                                             "C++ that the validator cannot check yet"};
  constexpr const char *SIDE_KEYS[SIDES] = {"code", "libraries", "standard_library", "validator"};

  struct Problem
  {
    unsigned line = 0;
    unsigned column = 0;
    std::string rule;
    std::string text;
    std::string function;

    auto operator<=>(const Problem &) const = default;

    auto key() const -> std::string
    {
      return rule + ": " + text;
    }
  };

  struct File
  {
    std::string profile;
    bool stated = false;
    std::set<std::string> includes;
    std::set<Problem> problems;
    std::set<std::string> functions;                    // With their line.
    std::map<std::string, std::set<std::string>> stuck; // Those that do not pass, and why.
    unsigned readers = 0;                               // Compiled files that include this one, or are it.
  };

  struct Project
  {
    std::map<std::string, File> files;             // By the path from the current directory.
    std::map<std::string, std::string> unreadable; // And why.
    std::map<std::string, std::string> settings;   // What the build has to change, by rule.
    unsigned read = 0;
    unsigned in_c = 0; // C files, which are left out.
    std::vector<migrate::Offered> offers;
  };

  // About how the program is built, so one change solves it everywhere.
  auto is_setting(StringRef rule) -> bool
  {
    return rule == "unhardened" || rule == "unchecked-arithmetic" || rule == "finite-loops" || rule == "stack-probes" ||
           rule == "exception-border" || rule == "module";
  }

  // Only says that a file was read by itself, which this program always does.
  auto is_about_run(StringRef rule) -> bool
  {
    return rule == "not-linked" || rule == "link-mismatch" || rule == "build-mismatch" || rule == "not-checked";
  }

  // The first name in quotes.
  auto quoted(StringRef text) -> StringRef
  {
    const size_t from = text.find('\'');
    const size_t to = from == StringRef::npos ? from : text.find('\'', from + 1);
    return to == StringRef::npos ? StringRef() : text.slice(from + 1, to);
  }

  auto side_of(StringRef rule, StringRef text) -> Side
  {
    if (rule == "unsupported")
      return Validator;
    if (rule != "unknown-library" && rule != "unchecked-call")
      return Code;
    const StringRef name = quoted(text);
    if (rule == "unchecked-call" && !text.contains("system function"))
      return Code;
    return name.starts_with("std::") || name.starts_with("__") || !name.contains("::") ? Std : Outside;
  }

  // What has to be done, so that reasons that go away together count as one.
  auto task_of(StringRef reason, const std::string &function) -> std::string
  {
    const auto [rule, text] = reason.split(": ");
    const std::string name = quoted(text).str();
    switch (side_of(rule, text))
    {
    case Outside: {
      // The class, or the namespace of a function.
      const std::string owner = StringRef(name).rsplit("::").first.str();
      return "wrap what is used of " + owner;
    }
    case Std:
      if (!text.starts_with("'")) // It says what is wrong instead of what is missing.
        return text.contains("iterator") || text.contains("end()")
                   ? "write loops whose iterators the validator can follow"
                   : "the validator cannot check: " + text.str();
      return "the validator does not know " + name;
    case Validator:
      return "the validator cannot check: " + text.str();
    default:
      if (rule == "missing-lifetime" && text.contains("cannot be called from Strict"))
        return "write the lifetimes of " + name;
      if (rule == "missing-lifetime" && text.starts_with("this function was not borrow checked"))
        return "write the lifetimes of " + StringRef(function).split(' ').second.str();
      return rule.str() + " in " + function;
    }
  }

  // Names of lambdas and unnamed types contain a path and a line, which change without a reason.
  auto stable(std::string text) -> std::string
  {
    for (const char *inner : {"std::__1::__fs::", "std::__1::", "std::__cxx11::"})
      for (size_t at = text.find(inner); at != std::string::npos; at = text.find(inner))
        text.replace(at, StringRef(inner).size(), "std::");
    static const Regex place(" at [^()']*:[0-9]+:[0-9]+\\)");
    while (place.match(text))
      text = place.sub(")", text);
    return text;
  }

  // Whether a path from the current directory belongs to the project.
  auto is_ours(StringRef file) -> bool
  {
    static const std::string build = shorten(g_build) + "/";
    if (av::is_outside(file) || file.starts_with(build))
      return false;
    static const std::vector<std::string> others = [] {
      std::vector<std::string> all(g_exclude.begin(), g_exclude.end());
      all.insert(all.end(), g_believe.begin(), g_believe.end());
      return all;
    }();
    return !av::is_in(file, others);
  }

  // Whether it is one that was asked for.
  auto is_counted(StringRef file) -> bool
  {
    static const std::vector<std::string> paths = [] {
      std::vector<std::string> all;
      for (const std::string &p : g_paths)
        all.push_back(shorten(p));
      return all;
    }();
    if (!is_ours(file))
      return false;
    if (paths.empty())
      return true;
    return std::any_of(paths.begin(), paths.end(), [&](const std::string &p) {
      return file == p || file.starts_with(p + "/") || shorten(".") == p;
    });
  }

  auto add_results(Project &project, const json::Object &results) -> void
  {
    const auto text = [](const json::Object &o, StringRef key) { return o.getString(key).value_or("").str(); };
    std::set<std::string> read;
    if (const json::Object *files = results.getObject("files"))
      for (const auto &[path, value] : *files)
      {
        const std::string name = shorten(path.str());
        if (!is_ours(name) || !value.getAsObject())
          continue;
        const json::Object &o = *value.getAsObject();
        File &f = project.files[name];
        f.profile = text(o, "profile");
        f.stated = o.getBoolean("stated").value_or(false);
        read.insert(name);
        if (const json::Array *includes = o.getArray("includes"))
          for (const json::Value &i : *includes)
            if (const std::string to = shorten(i.getAsString().value_or("").str()); is_ours(to) && to != name)
            {
              f.includes.insert(to);
              read.insert(to);
            }
      }
    for (const std::string &name : read)
      ++project.files[name].readers;

    if (const json::Array *all = results.getArray("diagnostics"))
      for (const json::Value &v : *all)
      {
        const json::Object &o = *v.getAsObject();
        const std::string rule = text(o, "rule");
        if (text(o, "severity") != "error" || is_about_run(rule))
          continue;
        if (is_setting(rule))
        {
          project.settings.emplace(rule, text(o, "text"));
          continue;
        }
        const std::string name = shorten(text(o, "file"));
        if (const json::Object *offer = o.getObject("offer"); offer && is_counted(name))
        {
          const auto places = [&](const json::Array *all) {
            std::vector<migrate::Insertion> out;
            for (const json::Value &i : *all)
              out.push_back({shorten(text(*i.getAsObject(), "file")),
                             static_cast<size_t>(i.getAsObject()->getInteger("offset").value_or(0)),
                             text(*i.getAsObject(), "text")});
            return out;
          };
          const std::string said = text(o, "text");
          migrate::Offered to{stable(text(o, "function")),
                              quoted(StringRef(said)).str(),
                              text(*offer, "lifetime"),
                              places(offer->getArray("insert")),
                              {},
                              {}};
          for (const json::Value &s : *offer->getArray("sources"))
            to.sources.push_back(places(s.getAsObject()->getArray("insert")));
          for (const json::Value &s : *offer->getArray("results"))
            to.results.emplace_back(stable(text(*s.getAsObject(), "function")),
                                    places(s.getAsObject()->getArray("insert")));
          project.offers.push_back(std::move(to));
        }
        if (is_ours(name))
          project.files[name].problems.insert({static_cast<unsigned>(o.getInteger("line").value_or(0)),
                                               static_cast<unsigned>(o.getInteger("column").value_or(0)), rule,
                                               stable(text(o, "text")), stable(text(o, "function"))});
      }

    // "path:line name"
    const auto place = [&](StringRef where) -> std::pair<std::string, std::string> {
      static const Regex split("^(.*):([0-9]+) (.*)$");
      SmallVector<StringRef> m;
      if (!split.match(where, &m))
        return {};
      return {shorten(m[1].str()), stable((m[2] + " " + m[3]).str())};
    };
    if (const json::Array *all = results.getArray("strict_functions"))
      for (const json::Value &v : *all)
        if (const auto [file, function] = place(v.getAsString().value_or("")); !file.empty() && is_ours(file))
          project.files[file].functions.insert(function);
    if (const json::Object *all = results.getObject("strict_functions_refused"))
      for (const auto &[where, reasons] : *all)
        if (const auto [file, function] = place(where.str()); !file.empty() && is_ours(file))
          for (const json::Value &r : *reasons.getAsArray())
            if (const StringRef reason = r.getAsString().value_or(""); !is_setting(reason.split(": ").first))
              project.files[file].stuck[function].insert(stable(reason.str()));
  }

  auto fail(const Twine &why) -> void
  {
    errs() << av::paint(av::Color::Red, "auxid-migrate: ", true) << why << "\n";
  }

  // The C++ files of the project that are compiled.
  auto find_sources(std::set<std::string> &sources, unsigned &in_c) -> bool
  {
    std::string why;
    const std::set<std::string> all = av::compiled_files(g_build, why);
    if (all.empty())
    {
      fail(why + ". The build directory is -p=<dir>");
      return false;
    }
    in_c = 0;
    for (const std::string &file : all)
      if (is_ours(shorten(file)))
      {
        if (StringRef(file).ends_with(".c"))
          ++in_c;
        else
          sources.insert(file);
      }
    if (sources.empty())
    {
      fail("no C++ file of " + g_build + " is below the current directory. Run this from the top of the project");
      return false;
    }
    return true;
  }

  auto counted(size_t n, const std::string &what) -> std::string
  {
    return std::to_string(n) + " " + what + (n == 1 ? "" : "s");
  }

  // What was asked for and is in nothing that was read. Without this, a wrong name would pass every check.
  auto find_unread(const Project &project) -> std::string
  {
    for (const std::string &p : g_paths)
    {
      const std::string name = shorten(p);
      const auto is_it = [&](const auto &entry) {
        const StringRef file = entry.first;
        return is_ours(file) && (file == name || file.starts_with(name + "/") || shorten(".") == name);
      };
      if (std::any_of(project.files.begin(), project.files.end(), is_it) ||
          std::any_of(project.unreadable.begin(), project.unreadable.end(), is_it))
        continue;
      if (!fs::exists(p))
      {
        if (g_from_baseline) // Files may be deleted later.
          continue;
        return p + " does not exist";
      }
      if (StringRef(name).ends_with(".c"))
        return p + " is a C file. Only C++ files are read";
      return p + " was not read. It is not compiled in " + g_build + ", it is C, or it is excluded";
    }
    return "";
  }

  // `overlay` has other texts for some files, if it is not empty.
  auto read_files(Project &project, const std::string &validator, const std::set<std::string> &sources, unsigned jobs,
                  const std::string &overlay) -> bool
  {
    SmallString<128> dir;
    if (sys::fs::createUniqueDirectory("auxid-migrate", dir))
    {
      fail("cannot create a temporary directory");
      return false;
    }
    std::vector<std::string> others;
    for (const std::string &e : g_exclude)
      others.push_back("--exclude=" + e);
    for (const std::string &b : g_believe)
      others.push_back("--believe=" + b);
    if (!overlay.empty())
      others.push_back("--overlay=" + overlay);
    std::mutex lock;
    std::vector<std::string> files(sources.begin(), sources.end());
    {
      DefaultThreadPool pool(hardware_concurrency(jobs));
      for (size_t i = 0; i < files.size(); ++i)
        pool.async([&, i] {
          const std::string base = (dir + "/" + Twine(i)).str();
          const std::string out = base + ".json";
          const std::string err = base + ".txt";
          std::vector<StringRef> args = {validator, "check", "--profile=strict", "--compliance=off", "--json",
                                         "-p",      g_build};
          args.insert(args.end(), others.begin(), others.end());
          args.push_back(files[i]);
          av::start_log(out);
          av::start_log(err);
          const int code =
              sys::ExecuteAndWait(validator, args, std::nullopt, {StringRef(), StringRef(out), StringRef(err)});
          const auto printed = MemoryBuffer::getFile(out);
          const auto said = MemoryBuffer::getFile(err);
          std::optional<json::Value> results;
          if ((code == 0 || code == 1) && printed)
          {
            if (Expected<json::Value> v = json::parse((*printed)->getBuffer()))
              results = std::move(*v);
            else
              consumeError(v.takeError());
          }
          sys::fs::remove(out);
          sys::fs::remove(err);
          const std::lock_guard<std::mutex> held(lock);
          if (results && results->getAsObject())
          {
            add_results(project, *results->getAsObject());
            ++project.read;
            return;
          }
          // The first error is the one that caused the others.
          std::string why = code < 0 ? "the validator crashed" : "the validator failed";
          if (said)
          {
            SmallVector<StringRef> lines;
            (*said)->getBuffer().split(lines, '\n');
            for (const StringRef l : lines)
              if (l.contains("error: "))
              {
                why = l.split("error: ").second.str();
                break;
              }
          }
          project.unreadable.emplace(shorten(files[i]), why);
        });
      pool.wait();
    }
    sys::fs::remove_directories(dir);
    return true;
  }

  auto read_project(Project &project, const std::string &validator) -> bool
  {
    std::set<std::string> sources;
    if (!find_sources(sources, project.in_c) || !read_files(project, validator, sources, g_jobs, ""))
      return false;
    if (project.read == 0)
    {
      fail("no file could be read. The first one: " + project.unreadable.begin()->first + ": " +
           project.unreadable.begin()->second);
      return false;
    }
    if (const std::string unread = find_unread(project); !unread.empty())
    {
      fail(unread);
      return false;
    }
    return true;
  }

  // Such as "in 12 compiled files (3 C files left out)".
  auto extent(const Project &project) -> std::string
  {
    return "in " + counted(project.read, "compiled file") +
           (project.in_c != 0 ? " (" + counted(project.in_c, "C file") + " left out)" : "");
  }

  // ---- What to do first

  // A header and the files that define what it declares have to become Strict together.
  struct Part
  {
    std::vector<std::string> files;
    std::set<size_t> uses;
    size_t users = 0; // Parts that need this one, also through others.
    size_t functions = 0;
    size_t stuck = 0;
    size_t places = 0;
    size_t waiting = 0; // Of the places, those that the project cannot solve by changing its own code.
    bool done = false;  // Every file states its profile.
    bool ready = false; // Nothing is wrong in it, or in what it uses.
    size_t step = 0;    // 1 can be done now, 2 after some of those, and so on.
  };

  auto find_parts(const Project &project) -> std::vector<Part>
  {
    // A source file belongs to a header that it includes and that has the same name.
    std::map<std::string, std::string> home;
    for (const auto &[name, f] : project.files)
    {
      home[name] = name;
      for (const std::string &i : f.includes)
        if (fs::path(i).stem() == fs::path(name).stem() && f.readers == 1)
          home[name] = i;
    }
    std::map<std::string, size_t> index;
    std::vector<Part> parts;
    const auto part_of = [&](const std::string &name) -> size_t {
      const auto it = home.find(name);
      const std::string &h = it == home.end() ? name : it->second;
      const auto [at, added] = index.emplace(h, parts.size());
      if (added)
        parts.emplace_back();
      return at->second;
    };
    for (const auto &[name, f] : project.files)
    {
      const size_t at = part_of(name);
      for (const std::string &i : f.includes)
        if (const size_t to = part_of(i); to != at)
          parts[at].uses.insert(to);
      Part &p = parts[at];
      p.done = (p.files.empty() || p.done) && f.stated && f.profile != "legacy" && f.profile != "standard";
      p.files.push_back(name);
      p.functions += f.functions.size();
      p.stuck += f.stuck.size();
      p.places += f.problems.size();
      for (const Problem &x : f.problems)
        p.waiting += side_of(x.rule, x.text) == Std || side_of(x.rule, x.text) == Validator ? 1 : 0;
    }
    for (size_t i = 0; i < parts.size(); ++i)
    {
      std::set<size_t> seen = {i};
      std::vector<size_t> open = {i};
      while (!open.empty())
      {
        const size_t at = open.back();
        open.pop_back();
        for (const size_t to : parts[at].uses)
          if (seen.insert(to).second)
          {
            ++parts[to].users;
            open.push_back(to);
          }
      }
    }
    return parts;
  }

  // Strict files can only rely on Strict and Trusted ones, so what others use comes first. Among those that are
  // possible, the one with the most users for the fewest places.
  auto put_in_order(std::vector<Part> &parts) -> std::vector<size_t>
  {
    std::vector<size_t> order;
    std::vector<bool> placed(parts.size());
    size_t left = 0;
    for (size_t i = 0; i < parts.size(); ++i)
      if (parts[i].done)
        placed[i] = true;
      else
        ++left;
    for (; left != 0; --left)
    {
      const auto blocked = [&](size_t i) {
        return std::any_of(parts[i].uses.begin(), parts[i].uses.end(), [&](size_t u) { return !placed[u]; });
      };
      const auto worth = [&](size_t i) {
        return static_cast<double>(1 + parts[i].users) / static_cast<double>(1 + parts[i].places);
      };
      size_t best = parts.size();
      for (size_t i = 0; i < parts.size(); ++i)
        if (!placed[i] &&
            (best == parts.size() || std::pair(!blocked(i), worth(i)) > std::pair(!blocked(best), worth(best))))
          best = i; // Files that include each other are never free, so then the best of them goes first.
      for (const size_t u : parts[best].uses)
        if (placed[u] && !parts[u].done)
          parts[best].step = std::max(parts[best].step, parts[u].step);
      ++parts[best].step;
      parts[best].ready =
          parts[best].places == 0 && std::all_of(parts[best].uses.begin(), parts[best].uses.end(),
                                                 [&](size_t u) { return parts[u].done || parts[u].ready; });
      placed[best] = true;
      order.push_back(best);
    }
    return order;
  }

  struct Task
  {
    std::string what;
    Side side;
    size_t names;     // How many different things it is about, for calls.
    size_t functions; // In which it stands in the way.
    size_t freed;     // Pass if this is done after the ones before it.
  };

  auto rank_tasks(const std::vector<std::pair<std::string, std::set<std::string>>> &stuck,
                  const std::map<std::string, Side> &sides) -> std::vector<Task>
  {
    std::vector<std::set<std::string>> left;
    std::map<std::string, size_t> total;
    for (const auto &[_, tasks] : stuck)
    {
      left.push_back(tasks);
      for (const std::string &t : tasks)
        ++total[t];
    }
    std::vector<Task> ranked;
    const size_t most = g_limit == 0 ? total.size() : std::min<size_t>(g_limit, total.size());
    while (ranked.size() < most)
    {
      std::map<std::string, double> score;
      for (const auto &tasks : left)
        for (const std::string &t : tasks)
          score[t] += 1.0 / static_cast<double>(tasks.size() * tasks.size());
      if (score.empty())
        break;
      const auto best = std::max_element(score.begin(), score.end(),
                                         [](const auto &a, const auto &b) { return a.second < b.second; });
      Task t{best->first, sides.at(best->first), 0, total[best->first], 0};
      for (auto &tasks : left)
        if (tasks.erase(t.what) != 0 && tasks.empty())
          ++t.freed;
      ranked.push_back(std::move(t));
    }
    return ranked;
  }

  auto percent(size_t n, size_t of) -> size_t
  {
    return of == 0 ? 100 : 100 * n / of;
  }

  auto print_unreadable(const Project &project, raw_ostream &out) -> void
  {
    if (project.unreadable.empty())
      return;
    out << "\nNOT READ, so nothing is known about them (" << project.unreadable.size() << "):\n";
    size_t n = 0;
    for (const auto &[file, why] : project.unreadable)
      if (g_limit == 0 || n++ < g_limit)
        out << "  " << file << ": " << why << "\n";
  }

  // For AI agents: one line for problems in a file that say the same, with all places.
  auto print_places(const std::string &file, const std::vector<const Problem *> &same, raw_ostream &out) -> void
  {
    out << file << ":";
    for (size_t i = 0; i < same.size(); ++i)
      out << (i == 0 ? "" : ",") << same[i]->line << ":" << same[i]->column;
    std::string text = same[0]->text;
    std::replace(text.begin(), text.end(), '\n', ' ');
    out << " " << same[0]->rule << ": " << text << "\n";
  }

  auto print_rules(const std::map<std::string, size_t> &counts, raw_ostream &out) -> void
  {
    if (!counts.empty())
      out << "\nrules:\n";
    for (const auto &[name, n] : counts)
      if (const av::Rule *r = av::find_rule(name))
        out << name << " (" << n << "): " << r->why << " Fix: " << r->fix << "\n";
  }

  auto join(const std::vector<std::string> &files) -> std::string
  {
    std::string all;
    for (const std::string &f : files)
      all += (all.empty() ? "" : " + ") + f;
    return all;
  }

  // What to do next, instead of an overview of everything.
  auto print_next(const Project &project, const std::vector<Part> &parts, const std::vector<size_t> &order,
                  raw_ostream &out) -> void
  {
    std::vector<const Part *> ready;
    std::vector<const Part *> open;
    size_t done = 0;
    for (const size_t i : order)
      if (parts[i].ready && parts[i].done)
        ++done;
      else
        (parts[i].ready ? ready : open).push_back(&parts[i]);
    if (done != 0)
      out << "done: " << done << " of " << order.size() << (order.size() == 1 ? " step" : " steps") << "\n";
    for (const auto &[rule, text] : project.settings)
      out << "build: " << text << " [" << rule << "]\n";
    if (!ready.empty())
    {
      out << "ready for AU_PROFILE(strict), 'fix --write' adds it:";
      for (const Part *p : ready)
        out << " " << join(p->files);
      out << "\n";
    }
    if (open.empty())
    {
      out << (ready.empty() && project.settings.empty() ? "nothing is left to do\n" : "");
      return;
    }

    const Part &now = *open.front();
    out << "next: " << join(now.files) << ", " << now.functions - now.stuck << " of "
        << counted(now.functions, "function") << (now.functions == 1 ? " passes" : " pass") << ", used by " << now.users
        << "\n";
    std::map<std::string, size_t> counts;
    size_t lines = 0;
    size_t left_out = 0;
    for (const std::string &name : now.files)
    {
      const auto f = project.files.find(name);
      if (f == project.files.end())
        continue;
      std::map<std::string, std::vector<const Problem *>> same;
      std::vector<const std::vector<const Problem *> *> in_order;
      for (const Problem &p : f->second.problems)
      {
        auto &all = same[p.key()];
        if (all.empty())
          in_order.push_back(&all);
        all.push_back(&p);
        ++counts[p.rule];
      }
      for (const auto *all : in_order)
        if (g_limit.getNumOccurrences() != 0 && g_limit != 0 && lines++ >= g_limit)
          left_out += all->size();
        else
          print_places(name, *all, out);
    }
    if (left_out != 0)
      out << "and " << counted(left_out, "more place") << ", use --limit=0 to see them\n";
    if (counts.empty())
      out << "nothing is wrong in it, but what it uses comes first\n";
    constexpr size_t MOST = 5;
    if (open.size() > 1)
      out << "then:";
    for (size_t i = 1; i < open.size() && i <= MOST; ++i)
      out << (i == 1 ? " " : ", ") << join(open[i]->files);
    if (open.size() > MOST + 1)
      out << ", and " << open.size() - MOST - 1 << " more";
    if (open.size() > 1)
      out << "\n";
    print_rules(counts, out);
    out << "\n'fix --write' writes the lifetimes that follow from the code. Change what a function does only where it "
           "is "
           "wrong, and let 'check' and the project's own tests pass before the next files.\n";
  }

  auto report(const Project &project) -> int
  {
    size_t files = 0;
    size_t functions = 0;
    size_t unseen = 0;
    std::vector<std::pair<std::string, std::set<std::string>>> stuck;
    std::map<std::string, Side> sides;
    std::map<std::string, std::set<std::string>> names;
    size_t blocked[SIDES] = {};
    size_t alone[SIDES] = {};
    for (const auto &[name, f] : project.files)
    {
      if (!is_counted(name))
        continue;
      ++files;
      functions += f.functions.size();
      for (const auto &[function, reasons] : f.stuck)
      {
        std::set<std::string> tasks;
        std::set<Side> of;
        bool open = true;
        for (const std::string &r : reasons)
        {
          const auto [rule, text] = StringRef(r).split(": ");
          const std::string task = task_of(r, name + ":" + function);
          open = open && !text.starts_with("this function was not borrow checked");
          sides.emplace(task, side_of(rule, text));
          of.insert(side_of(rule, text));
          names[task].insert(quoted(text).str());
          tasks.insert(task);
        }
        unseen += open ? 0 : 1;
        for (const Side s : of)
        {
          ++blocked[s];
          alone[s] += of.size() == 1 ? 1 : 0;
        }
        stuck.emplace_back(name + ":" + function, std::move(tasks));
      }
    }
    std::vector<Task> tasks = rank_tasks(stuck, sides);
    for (Task &t : tasks)
      t.names = names[t.what].size();
    std::vector<Part> parts = find_parts(project);
    std::vector<size_t> order = put_in_order(parts);
    std::erase_if(order, [&](size_t i) {
      return std::none_of(parts[i].files.begin(), parts[i].files.end(), [](const auto &f) { return is_counted(f); });
    });
    std::map<std::string, std::pair<size_t, size_t>> rules; // In how many functions, and in how many as the only one.
    for (const auto &[name, f] : project.files)
      if (is_counted(name))
        for (const auto &[_, reasons] : f.stuck)
        {
          std::set<std::string> of;
          bool only = true;
          for (const std::string &r : reasons)
          {
            const auto [rule, text] = StringRef(r).split(": ");
            only = only && side_of(rule, text) == Code;
            if (side_of(rule, text) == Code)
              of.insert(rule.str());
          }
          for (const std::string &rule : of)
          {
            ++rules[rule].first;
            rules[rule].second += only && of.size() == 1 ? 1 : 0;
          }
        }
    std::vector<std::pair<std::string, std::pair<size_t, size_t>>> by_rule(rules.begin(), rules.end());
    std::stable_sort(by_rule.begin(), by_rule.end(),
                     [](const auto &a, const auto &b) { return a.second.first > b.second.first; });
    const size_t passing = functions - stuck.size();
    size_t ready = 0;
    for (const size_t i : order)
      ready += parts[i].ready ? parts[i].files.size() : 0;

    raw_ostream &out = outs();
    if (g_agent)
    {
      out << "migrate: " << passing << " of " << counted(functions, "function") << " in " << counted(files, "file")
          << " would pass as Strict (" << percent(passing, functions) << "%)";
      if (unseen != 0)
        out << ", " << unseen << " cannot be looked into before the lifetimes are written";
      out << "\n";
      for (const auto &[file, why] : project.unreadable)
        out << "NOT READ, so nothing is known about it: " << file << ": " << why << "\n";
      print_next(project, parts, order, out);
      return project.unreadable.empty() ? 0 : 2;
    }
    if (g_json)
    {
      json::Object why;
      for (size_t s = 0; s < SIDES; ++s)
        why[SIDE_KEYS[s]] = json::Object{{"functions", static_cast<int64_t>(blocked[s])},
                                         {"functions_only_by_this", static_cast<int64_t>(alone[s])}};
      json::Object own;
      for (const auto &[rule, n] : by_rule)
        own[rule] = json::Object{{"functions", static_cast<int64_t>(n.first)},
                                 {"functions_only_by_this", static_cast<int64_t>(n.second)}};
      json::Array first;
      for (const Task &t : tasks)
        first.push_back(json::Object{{"task", t.what},
                                     {"about", SIDE_KEYS[t.side]},
                                     {"names", static_cast<int64_t>(t.names)},
                                     {"functions", static_cast<int64_t>(t.functions)},
                                     {"functions_freed", static_cast<int64_t>(t.freed)}});
      json::Array next;
      for (const size_t i : order)
        next.push_back(json::Object{{"files", json::Array(parts[i].files)},
                                    {"step", static_cast<int64_t>(parts[i].step)},
                                    {"ready", parts[i].ready},
                                    {"functions", static_cast<int64_t>(parts[i].functions)},
                                    {"functions_passing", static_cast<int64_t>(parts[i].functions - parts[i].stuck)},
                                    {"places", static_cast<int64_t>(parts[i].places)},
                                    {"places_for_validator", static_cast<int64_t>(parts[i].waiting)},
                                    {"used_by", static_cast<int64_t>(parts[i].users)}});
      json::Object lost;
      for (const auto &[file, reason] : project.unreadable)
        lost[file] = reason;
      json::Object settings;
      for (const auto &[rule, text] : project.settings)
        settings[rule] = text;
      out << formatv("{0:2}\n", json::Value(json::Object{{"files", static_cast<int64_t>(files)},
                                                         {"functions", static_cast<int64_t>(functions)},
                                                         {"functions_passing", static_cast<int64_t>(passing)},
                                                         {"functions_not_looked_into", static_cast<int64_t>(unseen)},
                                                         {"build_settings", std::move(settings)},
                                                         {"blocked_by", std::move(why)},
                                                         {"rules_in_code", std::move(own)},
                                                         {"tasks", std::move(first)},
                                                         {"order", std::move(next)},
                                                         {"unreadable", std::move(lost)}}));
      return project.unreadable.empty() ? 0 : 2;
    }

    out << counted(files, "file") << ", " << counted(functions, "function") << ". " << passing << " ("
        << percent(passing, functions) << "%) would pass as Strict today, without a change.\n";
    if (ready != 0)
      out << counted(ready, "file") << " can get AU_PROFILE(strict) right now.\n";
    if (unseen != 0)
      out << counted(unseen, "function")
          << " cannot be looked into until the lifetimes are written, so more may show up "
          << "there.\n";
    print_unreadable(project, out);

    if (!project.settings.empty())
    {
      out << "\nOne change to the build, for all files:\n";
      for (const auto &[rule, text] : project.settings)
        out << "  " << text << " [" << rule << "]\n";
    }

    if (!stuck.empty())
    {
      out << "\nWhat stands in the way\n  functions  only this\n";
      for (size_t s = 0; s < SIDES; ++s)
        if (blocked[s] != 0)
          out << format("  %9zu  %9zu  ", blocked[s], alone[s]) << SIDE_NAMES[s] << "\n";
      if (!by_rule.empty())
        out << "\nIn your own code\n  functions  only this\n";
      for (const auto &[rule, n] : by_rule)
      {
        const av::Rule *known = av::find_rule(rule);
        out << format("  %9zu  %9zu  ", n.first, n.second) << rule << ": " << (known ? known->fix : "") << "\n";
      }
      out << "\nBiggest gains, one after another\n  functions  then pass\n";
      size_t total = passing;
      for (const Task &t : tasks)
      {
        total += t.freed;
        out << format("  %9zu  %8zu%%  ", t.functions, percent(total, functions)) << t.what;
        if (t.side == Outside)
          out << " (" << counted(t.names, "name") << ")";
        out << "\n";
      }
    }

    out << "\nFiles, in the order that pays off\n  step  passing   places  used by\n";
    size_t n = 0;
    for (const size_t i : order)
    {
      if (g_limit != 0 && n++ == g_limit)
      {
        out << "  and " << order.size() - g_limit << " more, use --limit=0 to see them\n";
        break;
      }
      const Part &p = parts[i];
      out << format("  %4zu  %3zu/%-4zu %7zu  %7zu  ", p.step, p.functions - p.stuck, p.functions, p.places, p.users);
      for (size_t k = 0; k < p.files.size(); ++k)
        out << (k == 0 ? "" : " + ") << p.files[k];
      out << "\n";
    }
    return project.unreadable.empty() ? 0 : 2;
  }

  // ---- The baseline

  using Counts = std::map<std::string, size_t>;

  // Without lines, so that code can move.
  struct Baseline
  {
    std::map<std::string, Counts> problems;
    std::map<std::string, std::set<std::string>> unseen; // Functions that could not be looked into.
    std::set<std::string> settings;
    std::set<std::string> unreadable;
    std::string written_by; // The version. Empty before 0.15.2.
  };

  auto baseline_of(const Project &project) -> Baseline
  {
    Baseline b;
    for (const auto &[name, f] : project.files)
    {
      if (!is_counted(name))
        continue;
      for (const Problem &p : f.problems)
        ++b.problems[name][p.key()];
      for (const auto &[function, reasons] : f.stuck)
        for (const std::string &r : reasons)
          if (StringRef(r).contains(": this function was not borrow checked"))
            b.unseen[name].insert(StringRef(function).split(' ').second.str());
    }
    for (const auto &[rule, _] : project.settings)
      b.settings.insert(rule);
    for (const auto &[file, _] : project.unreadable)
      b.unreadable.insert(file);
    return b;
  }

  auto read_baseline(Baseline &b) -> bool
  {
    const auto text = MemoryBuffer::getFile(g_baseline);
    if (!text)
    {
      fail(g_baseline + " is missing. Write it with 'auxid-migrate baseline'");
      return false;
    }
    Expected<json::Value> v = json::parse((*text)->getBuffer());
    if (!v)
      consumeError(v.takeError());
    const json::Object *o = v ? v->getAsObject() : nullptr;
    if (!o || o->getInteger("version") != 1 || !o->getObject("problems"))
    {
      fail(g_baseline + " is not a baseline that this version can read");
      return false;
    }
    for (const auto &[file, counts] : *o->getObject("problems"))
      if (counts.getAsObject())
        for (const auto &[key, n] : *counts.getAsObject())
          b.problems[file.str()][key.str()] = static_cast<size_t>(std::max<int64_t>(0, n.getAsInteger().value_or(0)));
    const auto strings = [](const json::Array *a, std::set<std::string> &to) {
      if (a)
        for (const json::Value &s : *a)
          to.insert(s.getAsString().value_or("").str());
    };
    if (const json::Object *unseen = o->getObject("not_looked_into"))
      for (const auto &[file, names] : *unseen)
        strings(names.getAsArray(), b.unseen[file.str()]);
    strings(o->getArray("build_settings"), b.settings);
    strings(o->getArray("unreadable"), b.unreadable);
    // The files that it is about are a part of it, or a check could quietly look at less.
    std::set<std::string> paths;
    strings(o->getArray("paths"), paths);
    std::set<std::string> exclude;
    strings(o->getArray("exclude"), exclude);
    std::set<std::string> believe;
    strings(o->getArray("believe"), believe);
    if (g_paths.empty())
    {
      g_from_baseline = true;
      for (const std::string &p : paths)
        g_paths.push_back(p);
    }
    b.written_by = o->getString("auxid").value_or("").str();
    if (g_exclude.empty())
      for (const std::string &e : exclude)
        g_exclude.push_back(e);
    if (g_believe.empty())
      for (const std::string &e : believe)
        g_believe.push_back(e);
    return true;
  }

  auto write_baseline(const Baseline &b) -> bool
  {
    json::Object problems;
    for (const auto &[file, counts] : b.problems)
    {
      json::Object o;
      for (const auto &[key, n] : counts)
        o[key] = static_cast<int64_t>(n);
      problems[file] = std::move(o);
    }
    json::Object unseen;
    for (const auto &[file, names] : b.unseen)
      unseen[file] = json::Array(names);
    std::error_code failed;
    raw_fd_ostream out(g_baseline, failed);
    if (failed)
    {
      fail("cannot write " + g_baseline + ": " + failed.message());
      return false;
    }
    // The keys are sorted, so that git shows what changed.
    out << formatv("{0:2}\n", json::Value(json::Object{{"version", 1},
                                                       {"auxid", AUXID_VERSION},
                                                       {"paths", json::Array(g_paths)},
                                                       {"exclude", json::Array(g_exclude)},
                                                       {"believe", json::Array(g_believe)},
                                                       {"build_settings", json::Array(b.settings)},
                                                       {"unreadable", json::Array(b.unreadable)},
                                                       {"not_looked_into", std::move(unseen)},
                                                       {"problems", std::move(problems)}}));
    return true;
  }

  struct Change
  {
    size_t added = 0;
    size_t uncovered = 0; // In functions that could not be looked into before.
    size_t fixed = 0;
    size_t unreadable = 0;
    std::map<std::string, size_t> rules; // Of what was added.
  };

  auto compare(const Project &project, const Baseline &old, raw_ostream &out) -> Change
  {
    Change change;
    Baseline now = baseline_of(project);
    // What belonged to files that are gone may have moved to others.
    Counts moved;
    for (const auto &[file, counts] : old.problems)
      if (!project.files.count(file) && !project.unreadable.count(file))
        for (const auto &[key, n] : counts)
          moved[key] += n;
    for (const auto &[file, counts] : now.problems)
    {
      const auto before = old.problems.find(file);
      const auto unseen = old.unseen.find(file);
      for (const auto &[key, n] : counts)
      {
        size_t had = 0;
        if (before != old.problems.end())
          if (const auto it = before->second.find(key); it != before->second.end())
            had = it->second;
        if (n <= had)
          continue;
        size_t extra = n - had;
        const size_t taken = std::min(extra, moved[key]);
        moved[key] -= taken;
        extra -= taken;
        std::vector<const Problem *> places;
        for (const Problem &p : project.files.at(file).problems)
          if (p.key() == key)
          {
            if (extra != 0 && unseen != old.unseen.end() && unseen->second.count(p.function) != 0)
            {
              --extra;
              ++change.uncovered;
            }
            else
              places.push_back(&p);
          }
        if (extra == 0)
          continue;
        change.added += extra;
        change.rules[places.front()->rule] += extra;
        if (g_agent)
          print_places(file, places, out);
        else
          for (const Problem *p : places)
            out << file << ":" << p->line << ":" << p->column << ": error: " << p->text << " [" << p->rule << "]\n";
        if (places.size() > extra)
          out << file << ": note: " << extra << " of these " << places.size() << " " << (extra == 1 ? "is" : "are")
              << " new\n";
      }
    }
    for (const auto &[file, counts] : old.problems)
      for (const auto &[key, n] : counts)
      {
        if (project.unreadable.count(file))
          continue;
        const auto f = now.problems.find(file);
        const auto it = f == now.problems.end() ? Counts::iterator() : f->second.find(key);
        const size_t has = f == now.problems.end() || it == f->second.end() ? 0 : it->second;
        if (project.files.count(file) && n > has)
          change.fixed += n - has;
      }
    for (const auto &[_, n] : moved) // Whatever is left of files that are gone.
      change.fixed += n;
    for (const auto &[rule, text] : project.settings)
      if (!old.settings.count(rule))
      {
        out << "error: " << text << " [" << rule << "]\n";
        ++change.added;
      }
    for (const auto &[file, why] : project.unreadable)
      if (!old.unreadable.count(file))
      {
        out << file << ": error: cannot be read any more: " << why << "\n";
        ++change.unreadable;
      }
    return change;
  }

  auto check(const Project &project, const Baseline &old) -> int
  {
    const Change c = compare(project, old, outs());
    outs() << (c.added != 0        ? av::paint(av::Color::Red, "FAILED")
               : c.unreadable != 0 ? av::paint(av::Color::Yellow, "INCOMPLETE")
                                   : av::paint(av::Color::Green, "PASSED"))
           << ": " << counted(c.added, "new problem") << ", " << c.fixed << " fixed, " << extent(project) << "\n";
    if (!old.written_by.empty() && old.written_by != AUXID_VERSION)
      outs() << g_baseline << " is from auxid " << old.written_by << ", and this is " AUXID_VERSION
             << ". Another version can find other things\n";
    if (c.uncovered != 0)
      outs() << counted(c.uncovered, "problem") << " can only be seen now, because lifetimes were written. They do not "
             << "count as new\n";
    if (c.added == 0 && c.unreadable == 0 && (c.fixed != 0 || c.uncovered != 0))
      outs() << "Run 'auxid-migrate baseline' to keep it that way\n";
    if (g_agent)
      print_rules(c.rules, outs());
    return c.added != 0 ? 1 : c.unreadable != 0 ? 2 : 0;
  }

  auto baseline(const Project &project, const Baseline *old) -> int
  {
    if (old && !g_accept)
    {
      const Change c = compare(project, *old, outs());
      if (c.added != 0 || c.unreadable != 0)
      {
        outs() << g_baseline << " was not changed, because there are new problems. Fix them, or pass --accept-new\n";
        return 1;
      }
    }
    const Baseline now = baseline_of(project);
    if (!write_baseline(now))
      return 2;
    size_t n = 0;
    for (const auto &[_, counts] : now.problems)
      for (const auto &[key, count] : counts)
        n += count;
    outs() << "wrote " << g_baseline << " with " << counted(n, "problem") << " in "
           << counted(now.problems.size(), "file") << ". Looked " << extent(project) << "\n";
    print_unreadable(project, outs());
    return 0;
  }

  // ---- What follows from the code

  auto fix(const std::string &validator) -> int
  {
    std::set<std::string> sources;
    unsigned in_c = 0;
    if (!find_sources(sources, in_c))
      return 2;
    migrate::Fix f{g_build,
                   {sources.begin(), sources.end()},
                   g_write,
                   g_jobs,
                   g_limit.getNumOccurrences() ? size_t(g_limit) : 0,
                   {},
                   {}};
    f.read = [&](const std::string &source, const std::string &overlay) {
      Project p;
      migrate::Reading r;
      r.ok = read_files(p, validator, {source}, 1, overlay) && p.read == 1;
      if (!p.unreadable.empty())
        r.why = p.unreadable.begin()->second;
      for (const auto &[name, file] : p.files)
      {
        r.files.insert(name);
        for (const std::string &function : file.functions)
          r.functions.insert(StringRef(function).split(' ').second.str());
        for (const Problem &x : file.problems)
          r.problems[x.function].insert(name + ": " + x.key());
      }
      r.offers = std::move(p.offers);
      return r;
    };
    f.ready = [&](const std::string &overlay) {
      std::set<std::string> ready;
      Project p;
      if (!read_files(p, validator, sources, g_jobs, overlay) || !p.unreadable.empty() || !p.settings.empty())
      {
        if (!p.settings.empty())
          outs() << "No file can be Strict before the build is changed. 'auxid-migrate report' says how\n";
        return ready;
      }
      std::vector<Part> parts = find_parts(p);
      put_in_order(parts);
      for (const Part &part : parts)
        for (const std::string &file : part.files)
          if (part.ready && !part.done && is_counted(file))
            ready.insert(file);
      return ready;
    };
    return migrate::write_annotations(f);
  }

  constexpr const char *USAGE =
      "usage: auxid-migrate <command> [options] [files or folders]\n"
      "\n"
      "  report    how much would pass as Strict today, what stands in the way, and what to do first\n"
      "  baseline  write down the problems of today in auxid-baseline.json\n"
      "  check     fail only for problems that are not in the baseline\n"
      "  fix       write the lifetimes that follow from the code, and AU_PROFILE(strict) where all passes. Changes\n"
      "            files only with --write\n"
      "  remove    take all annotations out again, and compare the machine code. Changes files only with --write\n"
      "\n"
      "  -p=DIR          the build directory, with compile_commands.json (default: build)\n"
      "  --exclude=PATH  files or folders of other libraries, such as third_party/\n"
      "  --agent         'report' says what to do next, and 'check' is short, for AI agents\n"
      "  --believe=PATH  the same for libraries that are checked in a project of their own, such as Auxid\n"
      "\n"
      "Run it from the top of the project. Only --write changes your code.\n";
} // namespace

auto main(int argc, const char **argv) -> int
{
  const InitLLVM init(argc, argv);
  const std::string command = argc > 1 ? argv[1] : "";
  if (command == "--version")
  {
    outs() << "auxid-migrate " AUXID_VERSION "\n";
    return 0;
  }
  if (command != "report" && command != "baseline" && command != "check" && command != "fix" && command != "remove")
  {
    errs() << USAGE;
    return 2;
  }
  std::vector<const char *> args = {argv[0]};
  args.insert(args.end(), argv + 2, argv + argc);
  cl::HideUnrelatedOptions(g_category);
  cl::ParseCommandLineOptions(static_cast<int>(args.size()), args.data());

  if (command == "remove")
  {
    std::vector<std::string> others(g_exclude.begin(), g_exclude.end());
    others.insert(others.end(), g_believe.begin(), g_believe.end());
    return migrate::remove_annotations({g_build, {g_paths.begin(), g_paths.end()}, std::move(others), g_write, g_jobs});
  }

  Baseline old;
  const bool compared = command == "check" || (command == "baseline" && fs::exists(g_baseline.getValue()));
  if (compared && !read_baseline(old))
    return 2;

  std::string validator = g_validator;
  if (validator.empty())
    validator = (fs::path(sys::fs::getMainExecutable(argv[0], reinterpret_cast<void *>(&is_setting))).parent_path() /
                 (std::string("auxid-validator") + av::EXE))
                    .string();
  if (!sys::fs::can_execute(validator))
  {
    fail(validator + " was not found. Pass --validator=<path>");
    return 2;
  }

  if (command == "fix")
    return fix(validator);
  Project project;
  if (!read_project(project, validator))
    return 2;
  if (command == "report")
  {
    if (project.in_c != 0)
      errs() << counted(project.in_c, "C file") << " left out\n";
    return report(project);
  }
  if (command == "baseline")
    return baseline(project, compared ? &old : nullptr);
  return check(project, old);
}
