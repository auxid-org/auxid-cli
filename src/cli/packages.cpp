// auxid: packages, which are libraries by IASoft that were validated before they were published.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// These tools come with a list of the packages, and of the commits of each that were validated. A project has a package
// as a git submodule in packages/, so git remembers the exact commit, and no other lock file is needed.

#include "packages.hpp"

#include "create.hpp"
#include "paint.hpp"
#include "places.hpp"
#include "system.hpp"
#include "table.hpp"
#include "toml.hpp"

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <map>

using namespace llvm;
namespace fs = std::filesystem;
using av::Color, av::paint;

namespace cli
{
  namespace
  {
    struct Version
    {
      std::string name;
      std::string commit;
      std::string hash;       // Of its files, as hash_files() makes it.
      bool is_offered = true; // Otherwise it was not tested with these tools.
      bool is_hosted = false; // It is only in the hosted table.
    };

    struct Package
    {
      std::string name;
      std::string about;
      std::string url;
      std::string license;
      std::string target; // Of its CMake.
      std::string folder; // In packages/. The parts of one repository share it. Usually the name.
      std::string code;   // The folder in it that has what this package offers, if it is not everything.
      Args modules;
      std::string parts_variable;    // Tells the CMake of a repository with several parts which ones to build.
      Args parts;                    // This one, and those that it needs.
      Args needs;                    // Other packages, which are added first.
      Args submodules;               // Its own git submodules that a build needs. Never its libauxid.
      Args replaced_by;              // The packages to use now. Its versions stay valid.
      Args exclude;                  // Other people's code in it.
      std::vector<Version> versions; // The newest is first.
    };

    // A package has the version of the Auxid that it was tested with. A fourth number is a later one for the same
    // Auxid.
    auto auxid_of(StringRef version) -> StringRef
    {
      const size_t third = version.find('.', version.find('.', version.find('.') + 1) + 1);
      return version.count('.') > 2 ? version.take_front(third) : version;
    }

    auto read_package(const std::vector<Setting> &settings, const std::string &file, std::string &why)
        -> std::optional<Package>
    {
      Package p;
      std::map<std::string, std::string> hashes;
      const std::map<std::string, std::string *> texts = {
          {"name", &p.name},     {"about", &p.about},   {"url", &p.url},   {"license", &p.license},
          {"target", &p.target}, {"folder", &p.folder}, {"code", &p.code}, {"parts_variable", &p.parts_variable}};
      const std::map<std::string, Args *> lists = {{"modules", &p.modules},       {"exclude", &p.exclude},
                                                   {"parts", &p.parts},           {"needs", &p.needs},
                                                   {"submodules", &p.submodules}, {"replaced_by", &p.replaced_by}};
      for (const Setting &s : settings)
        if (s.table == "versions" && !s.is_list)
          p.versions.push_back({s.key, s.values[0], ""});
        else if (s.table == "sha256" && !s.is_list)
          hashes[s.key] = s.values[0];
        else if (const auto l = lists.find(s.key); s.table == "package" && l != lists.end() && s.is_list)
          *l->second = s.values;
        else if (const auto t = texts.find(s.key); s.table == "package" && t != texts.end() && !s.is_list)
          *t->second = s.values[0];
        else
        {
          why = file + ":" + std::to_string(s.line) + ": '" + s.key + "' is unknown";
          return std::nullopt;
        }
      for (Version &v : p.versions)
        v.hash = hashes[v.commit];
      if (any_of(p.versions, [](const Version &v) { return v.hash.size() != 64; }))
      {
        why = file + " has a version without its sha256";
        return std::nullopt;
      }
      if (p.name.empty() || p.url.empty() || p.target.empty() || p.versions.empty() ||
          p.parts.empty() != p.parts_variable.empty())
      {
        why = file + " is not complete";
        return std::nullopt;
      }
      if (p.folder.empty())
        p.folder = p.name;
      return p;
    }

    // Adds the packages of a table to the others, and the versions that are new.
    auto add_table(std::vector<Package> &all, const Table &table) -> void
    {
      std::map<std::string, std::vector<Setting>> by_name;
      for (Setting s : table.packages)
      {
        const auto [kind, name] = StringRef(s.table).split(' ');
        const std::string of = name.str();
        s.table = kind.str();
        by_name[of].push_back(std::move(s));
      }
      for (const auto &[name, settings] : by_name)
      {
        std::string why;
        auto p = read_package(settings, name, why);
        if (!p || p->name != name)
          continue; // It has something that these tools do not know yet, so they cannot add it right.
        for (Version &v : p->versions)
        {
          v.is_hosted = true;
          v.is_offered = is_contained(table.supported, auxid_of(v.name));
        }
        const auto old = find_if(all, [&](const Package &x) { return x.name == name; });
        if (old == all.end())
        {
          all.push_back(std::move(*p));
          continue;
        }
        // The table can be older than these tools. What describes the package comes from the one with the newest
        // version.
        std::vector<Version> versions = old->versions;
        for (const Version &v : p->versions)
          if (none_of(versions, [&](const Version &x) { return x.name == v.name; }))
            versions.push_back(v);
        stable_sort(versions, [](const Version &a, const Version &b) { return is_newer(a.name, b.name); });
        if (is_newer(p->versions[0].name, old->versions[0].name))
          *old = std::move(*p);
        old->versions = std::move(versions);
      }
    }

    // Every package, by name: those of this release, and those of the hosted table and of the one in the project. With
    // `look`, the hosted one is fetched.
    auto all_packages(std::string &why, const Project *project, bool look = false) -> std::vector<Package>
    {
      std::vector<Package> found;
      std::error_code failed;
      for (const auto &e : fs::directory_iterator(av::packages_dir(), failed))
      {
        if (e.path().extension() != ".toml")
          continue;
        const std::string file = e.path().string();
        const auto settings = read_toml(read(file).value_or(""), why);
        if (!settings)
        {
          why = file + ":" + why;
          return {};
        }
        auto p = read_package(*settings, file, why);
        if (!p)
          return {};
        found.push_back(std::move(*p));
      }
      if (std::getenv("AUXID_PACKAGES") == nullptr)
      {
        if (const Table *table = newest_table(look))
          add_table(found, *table);
        if (project)
          if (const auto table = project_table(project->root))
            add_table(found, *table);
      }
      sort(found, [](const Package &a, const Package &b) { return a.name < b.name; });
      return found;
    }

    auto folder_of(const Package &p) -> std::string
    {
      return "packages/" + p.folder;
    }

    auto knows(const Package &p, const std::string &commit) -> bool
    {
      return any_of(p.versions, [&](const Version &v) { return v.commit == commit; });
    }

    // A command such as target_link_libraries(app has this word in it.
    auto has_word(StringRef text, const std::string &command, const std::string &word) -> bool
    {
      return add_to_command(text, command, word, "").has_value();
    }

    // Other packages of the same repository may have parts there already.
    auto add_parts(StringRef text, const Package &package) -> std::optional<std::string>
    {
      std::optional<std::string> now = text.str();
      const std::string command = "set(" + package.parts_variable;
      for (const std::string &part : package.parts)
        if (now && !has_word(*now, command, part))
          now = add_to_command(*now, command, "", "    " + part);
      return now;
    }

    // The commit that is checked out. Empty if it was not fetched: git would then answer for the project around it.
    auto commit_of(const fs::path &dir) -> std::string
    {
      return fs::exists(dir / ".git")
                 ? StringRef(output_of("git", {"-C", dir.string(), "rev-parse", "HEAD"})).trim().str()
                 : "";
    }

    auto git_in(const fs::path &dir, Args more) -> Args
    {
      more.insert(more.begin(), {"--no-replace-objects", "-C", dir.string()});
      return more;
    }

    auto is_changed(const fs::path &dir) -> bool
    {
      return !output_of("git", git_in(dir, {"status", "--porcelain", "--ignore-submodules=all"})).empty();
    }

    // One line for each file of a commit: its mode, the SHA-256 of what is in it, and its path. A submodule has its
    // commit instead, or its own files if the package needs it. False if something is not there.
    auto list_files(const fs::path &dir, const std::string &commit, const std::string &before, const Args &submodules,
                    std::string &lines) -> bool
    {
      struct File
      {
        StringRef mode, id, path;
      };

      const std::string tree = output_of("git", git_in(dir, {"ls-tree", "-r", "-z", "--full-tree", commit}));
      std::vector<File> files;
      std::string ids;
      for (StringRef rest = tree; !rest.empty();)
      {
        const auto [entry, more] = rest.split('\0');
        rest = more;
        const auto [about, path] = entry.split('\t');
        const auto [mode, kind_and_id] = about.split(' ');
        const auto [kind, id] = kind_and_id.split(' ');
        files.push_back({mode, id, path});
        if (kind == "blob")
          ids += (id + "\n").str();
      }
      // All files at once, because one process for each of them takes minutes on Windows.
      SmallString<128> in, out;
      const auto git = av::find_program("git");
      if (files.empty() || !git || sys::fs::createTemporaryFile("auxid", "txt", in) ||
          sys::fs::createTemporaryFile("auxid", "bin", out))
        return false;
      Args args = git_in(dir, {"cat-file", "--batch"});
      args.insert(args.begin(), *git);
      const std::vector<StringRef> refs(args.begin(), args.end());
      const bool ran = write(in.str().str(), ids) &&
                       sys::ExecuteAndWait(*git, refs, std::nullopt, {in.str(), out.str(), std::nullopt}) == 0;
      auto all = MemoryBuffer::getFile(out, false, false);
      sys::fs::remove(in);
      StringRef rest = ran && all ? (*all)->getBuffer() : StringRef();
      bool good = ran && static_cast<bool>(all);
      for (const File &f : files)
      {
        if (!good)
          break;
        const std::string path = before + f.path.str();
        if (f.mode == "160000")
        {
          if (is_contained(submodules, path))
            good = commit_of(dir / f.path.str()) == f.id &&
                   list_files(dir / f.path.str(), f.id.str(), path + "/", {}, lines);
          else
            lines += (f.mode + " " + f.id + " " + path + "\n").str();
          continue;
        }
        const auto [head, more] = rest.split('\n'); // <id> blob <size>
        size_t size = 0;
        good = head.starts_with(f.id) && !head.rsplit(' ').second.getAsInteger(10, size) && size < more.size();
        if (!good)
          break;
        const auto hash = SHA256::hash(arrayRefFromStringRef(more.take_front(size)));
        lines += (f.mode + " " + toHex(hash, true) + " " + path + "\n").str();
        rest = more.drop_front(size + 1);
      }
      if (all)
        all->reset(); // Windows does not remove a file that is in use.
      sys::fs::remove(out);
      return good;
    }

    // Puts a text into a list of auxid.toml. The rest of the file stays as somebody wrote it.
    auto add_to_list(StringRef text, StringRef table, StringRef key, StringRef value) -> std::optional<std::string>
    {
      std::string why;
      const auto settings = read_toml(text.str(), why);
      if (!settings)
        return std::nullopt;
      const std::string quoted = "\"" + value.str() + "\"";
      const auto start_of = [&](int line) {
        size_t at = 0;
        for (int i = 1; i < line; ++i)
          at = text.find('\n', at) + 1;
        return at;
      };
      const auto s = find_if(*settings, [&](const Setting &x) { return x.table == table && x.key == key; });
      if (s == settings->end())
      {
        const std::string line = (key + " = [" + quoted + "]\n").str();
        SmallVector<StringRef> lines;
        text.split(lines, '\n');
        for (size_t i = 0; i < lines.size(); ++i)
          if (lines[i].split('#').first.trim() == ("[" + table + "]").str())
          {
            const size_t at = std::min(start_of(static_cast<int>(i) + 2), text.size());
            const bool ends = text.take_front(at).ends_with("\n");
            return (text.take_front(at) + (ends ? "" : "\n") + line + text.drop_front(at)).str();
          }
        return (text.rtrim() + "\n\n[" + table + "]\n" + line).str();
      }
      if (is_contained(s->values, value))
        return text.str();
      if (!s->is_list)
        return std::nullopt;
      // The end of the list, which is not inside a text or a comment.
      char quote = 0;
      size_t last = 0; // After the last thing in it.
      for (size_t i = text.find('[', start_of(s->line)); i < text.size(); ++i)
      {
        const char c = text[i];
        if (quote != 0)
        {
          if (c == '\\' && quote == '"')
            ++i;
          else if (c == quote)
            quote = 0;
          last = i + 1;
        }
        else if (c == '#')
          i = std::min(text.find('\n', i), text.size()) - 1;
        else if (c == ']')
        {
          const bool comma = !s->values.empty() && text[last - 1] != ',';
          const bool lines = text.slice(last, i).contains('\n');
          const std::string before = (comma ? "," : "") + std::string(lines ? "\n  " : s->values.empty() ? "" : " ");
          return (text.take_front(last) + before + quoted + text.drop_front(last)).str();
        }
        else if (!isSpace(c))
        {
          quote = c == '"' || c == '\'' ? c : 0;
          last = i + 1;
        }
      }
      return std::nullopt;
    }

    // Below auxid_setup_project(), because a package is built with the same settings as the project, and below the
    // packages that it needs, because it would bring its own copy of them otherwise.
    auto add_folder(StringRef text, const Package &package, const Args &folders_before) -> std::optional<std::string>
    {
      size_t start = 0;
      for (const std::string &folder : folders_before)
      {
        const size_t found = text.find("add_subdirectory(" + folder + ")");
        if (found == StringRef::npos)
          return std::nullopt;
        start = std::max(start, found);
      }
      const StringRef wanted = folders_before.empty() ? "auxid_setup_project()" : "endif()";
      size_t at = start;
      while (at < text.size())
      {
        const size_t end = std::min(text.find('\n', at), text.size() - 1) + 1;
        if (text.slice(at, end).split('#').first.trim() == wanted)
        {
          std::string parts;
          for (const std::string &part : package.parts)
            parts += "\n    " + part;
          if (!parts.empty())
            parts = "set(" + package.parts_variable + parts + "\n)\n";
          return (text.take_front(end) + "\n" + parts + "if(NOT TARGET " + package.target + ")\n    add_subdirectory(" +
                  folder_of(package) + ")\nendif()\n" + text.drop_front(end))
              .str();
        }
        at = end;
      }
      return std::nullopt;
    }

    auto usage(raw_ostream &out) -> int
    {
      out << "usage: auxid add package <name>[@version] [--agent]\n\n"
             "Puts a library into the project, at a version that was validated. If it is there already, it moves to "
             "the "
             "newest\nversion, or to the one that is named. 'auxid packages' lists all of them.\n";
      return &out == &errs() ? 2 : 0;
    }

    auto print_use(const Package &p) -> void
    {
      outs() << "Use it: " << paint(Color::Cyan, "import " + (p.modules.empty() ? p.name : p.modules[0]) + ";");
      if (p.modules.size() > 1)
        outs() << ", and also " << join(p.modules.begin() + 1, p.modules.end(), ", ");
      outs() << ". Look it up: " << paint(Color::Cyan, "auxid help " + p.name) << "\n";
    }

    // The newest one that was tested with these tools, and that is not newer than the Auxid of the project. If all are
    // newer, the newest.
    auto best_version(const Package &p, const std::string &library) -> const Version *
    {
      const Version *best = nullptr;
      for (const Version &v : p.versions)
      {
        if (!v.is_offered)
          continue;
        if (library.empty() || !is_newer(auxid_of(v.name), library))
          return &v;
        if (best == nullptr)
          best = &v;
      }
      return best;
    }

    // Without it, another computer could not know a version that is newer than its tools.
    auto keep_table(const Project &p, const Version &version, bool agent) -> bool
    {
      const Table *table = version.is_hosted ? newest_table(false) : nullptr;
      const auto old = project_table(p.root);
      if (!table || (old && old->serial >= table->serial))
        return true;
      if (!write(p.root / PROJECT_TABLE, table->text))
        return false;
      outs() << (agent ? "changed" : paint(Color::Yellow, "changed")) << " " << PROJECT_TABLE
             << ". Commit it with the rest\n";
      return true;
    }
  } // namespace

  auto hash_files(const fs::path &dir, const std::string &commit, const Args &submodules) -> std::string
  {
    std::string lines;
    if (!list_files(dir, commit, "", submodules, lines))
      return "";
    return toHex(SHA256::hash(arrayRefFromStringRef(lines)), true);
  }

  auto library_version(const fs::path &root) -> std::string
  {
    const std::string text = read((root / "libauxid/CMakeLists.txt").string()).value_or("");
    return StringRef(text)
        .split("project(Auxid VERSION ")
        .second.take_while([](char c) { return isDigit(c) || c == '.'; })
        .str();
  }

  auto print_package(StringRef name) -> bool
  {
    std::string why;
    const auto project = read_project(why);
    const std::vector<Package> all = all_packages(why, project ? &*project : nullptr);
    const auto p = find_if(all, [&](const Package &x) { return name == x.name; });
    if (p == all.end())
      return false;
    outs() << paint(Color::Bold, p->name) << ", a package. " << p->about << "\n  " << p->url << ", " << p->license
           << "\n";
    if (!p->replaced_by.empty())
      outs() << "  Use these now: " << join(p->replaced_by, ", ") << "\n";
    if (project && !commit_of(project->root / folder_of(*p)).empty())
      outs() << "  import " << join(p->modules, "; import ") << ";\n";
    else if (p->replaced_by.empty())
      outs() << "  Get it: " << paint(Color::Cyan, "auxid add package " + p->name) << "\n";
    return true;
  }

  auto code_of_package(const Project &p, StringRef name) -> std::string
  {
    std::string why;
    for (const Package &x : all_packages(why, &p))
      if (name == x.name)
        return (p.root / folder_of(x) / x.code / "").generic_string();
    return "";
  }

  auto list_packages(const Args &given) -> int
  {
    Args words;
    for (const std::string &a : given)
      if (a == "--help" || a == "-h")
      {
        outs() << "usage: auxid packages [words]\n\nLists the packages that 'auxid add package' can add, or those with "
                  "all of these words.\n";
        return 0;
      }
      else if (a != "--agent")
        words.push_back(StringRef(a).lower());
    std::string why;
    const auto project = read_project(why);
    if (!why.empty())
      return fail(why);
    const std::string library = project ? library_version(project->root) : "";
    const std::vector<Package> all = all_packages(why, project ? &*project : nullptr, true);
    if (!why.empty())
      return fail(why);
    bool any = false;
    for (const Package &p : all)
    {
      const std::string text = StringRef(p.name + " " + p.about + " " + join(p.modules, " ")).lower();
      if (!all_of(words, [&](const std::string &w) { return StringRef(text).contains(w); }))
        continue;
      std::string has = project ? commit_of(project->root / folder_of(p)) : "";
      const bool is_other = any_of(all, [&](const Package &x) { return x.folder == p.folder && knows(x, has); });
      if (is_other && !knows(p, has))
        has.clear(); // An older or a newer package of the same repository.
      if (!p.replaced_by.empty() && !knows(p, has))
        continue;
      const Version *best = best_version(p, library);
      if (best == nullptr)
        continue;
      any = true;
      const auto version = find_if(p.versions, [&](const Version &v) { return v.commit == has; });
      outs() << paint(Color::Bold, p.name) << " " << best->name << "  " << p.about << ". " << p.license
             << (has.empty()                   ? std::string()
                 : version == p.versions.end() ? ". Here at a commit that was not validated"
                                               : ". Here at " + version->name)
             << (p.replaced_by.empty() ? "" : ". Replaced by " + join(p.replaced_by, ", ")) << "\n";
    }
    if (!any)
      outs() << (all.empty() ? "there are no packages yet"
                             : "no package has these words. Without words, all are listed")
             << "\n";
    return any ? 0 : 1;
  }

  auto add_package(const Args &given) -> int
  {
    bool agent = false;
    Args names;
    for (const std::string &a : given)
      if (a == "--help" || a == "-h")
        return usage(outs());
      else if (a == "--agent")
        agent = true;
      else if (StringRef(a).starts_with("-"))
        return usage(errs());
      else
        names.push_back(a);
    if (names.size() != 1)
      return usage(errs());
    std::string why;
    const auto p = read_project(why);
    if (!p)
      return fail(why);
    const std::vector<Package> all = all_packages(why, &*p, true);
    if (!why.empty())
      return fail(why);
    const auto [name, wanted] = StringRef(names[0]).split('@');
    const auto package = find_if(all, [&](const Package &p) { return name == p.name; });
    if (package == all.end())
      return fail("there is no package '" + name + "'. 'auxid packages' lists all of them");
    if (!package->replaced_by.empty() && wanted.empty())
      return fail("'" + name + "' was replaced by " + join(package->replaced_by, ", ") + ". 'auxid packages " + name +
                  "' describes them. For the old one, name its version: " + name + "@" + package->versions[0].name);
    const Version *version = wanted.empty() ? best_version(*package, library_version(p->root)) : nullptr;
    for (const Version &v : package->versions)
      if (v.name == wanted)
        version = &v;
    if (version == nullptr && wanted.empty())
      return fail("no version of " + name + " was tested with these tools. Install auxid again to update them");
    if (version == nullptr)
    {
      Args known;
      for (const Version &v : package->versions)
        known.push_back(v.name);
      return fail(name + " has no version " + wanted + " that was validated. There is " + join(known, ", "));
    }

    if (!p->found || p->name.empty() || p->type.empty())
      return fail(Twine("this needs a project that 'auxid new' made, with a 'name' and a 'type' in ") + PROJECT_FILE);
    if (StringRef(p->type).starts_with("legacy_") && !package->modules.empty())
      return fail(name + " is a C++ module, and this project does not use modules");

    // What it needs comes first, at the versions that it was validated with.
    Args folders_before;
    for (const std::string &need : package->needs)
    {
      const auto needed = find_if(all, [&](const Package &x) { return x.name == need; });
      if (needed == all.end())
        return fail(name + " needs the package '" + need + "', which is not on the list");
      std::string at = version->name;
      for (const Version &v : reverse(needed->versions))
        if (v.is_offered && auxid_of(v.name) == auxid_of(version->name))
          at = v.name; // The newest of them, because that is the last one here.
      Args add = {need + "@" + at};
      if (agent)
        add.push_back("--agent");
      if (const int code = add_package(add); code != 0)
        return code;
      folders_before.push_back(folder_of(*needed));
    }

    const fs::path dir = p->root / folder_of(*package);
    const std::string where = dir.string();
    const auto say = [&](Color color, const std::string &verb, const std::string &rest) {
      outs() << (agent ? verb : paint(color, verb)) << " " << rest << "\n";
    };
    std::string problem;
    const auto choose = [&] {
      problem = "cannot get " + package->name + " " + version->name + " from " + package->url;
      if (run("git", {"-c", "advice.detachedHead=false", "-C", where, "checkout", "--quiet", "--detach",
                      version->commit}) != 0)
        return false;
      if (!package->submodules.empty())
      {
        Args update;
        if (fs::exists(package->url))
          update = {"-c", "protocol.file.allow=always"};
        update.insert(update.end(), {"-C", where, "submodule", "--quiet", "update", "--init", "--"});
        update.insert(update.end(), package->submodules.begin(), package->submodules.end());
        if (run("git", update) != 0)
          return false;
      }
      if (hash_files(dir, version->commit, package->submodules) == version->hash)
        return true;
      problem = "what came from " + package->url + " is not " + package->name + " " + version->name +
                " as it was validated: its SHA-256 differs. Do not use it, and please report this";
      return false;
    };

    const std::string code = code_target(*p);
    const std::string link = "target_link_libraries(" + code;
    const std::string has = commit_of(dir);
    const bool is_linked =
        has_word(read((p->root / "src/CMakeLists.txt").string()).value_or(""), link, package->target);
    if (!has.empty() && !is_linked && !knows(*package, has))
      for (const Package &old : all)
        if (old.folder == package->folder && !old.replaced_by.empty() && knows(old, has))
          return fail(folder_of(old) + " is still the older package '" + old.name +
                      "', which this one replaces. Take " +
                      "out its lines in CMakeLists.txt and src/CMakeLists.txt, run: git rm -f " + folder_of(old) +
                      ", and then add " + name);

    // It is there: only the version changes.
    if (!has.empty() && has != version->commit)
    {
      if (is_changed(dir))
        return fail(folder_of(*package) + " has changes of yours, so it stays as it is");
      if (run("git", {"-C", where, "fetch", "--quiet", "origin"}) != 0 || !choose())
      {
        run("git", {"-c", "advice.detachedHead=false", "-C", where, "checkout", "--quiet", "--detach", has});
        return fail(problem.empty() ? "cannot fetch from " + package->url : problem);
      }
      if (run("git", {"-C", p->root.string(), "add", folder_of(*package)}) != 0)
        return fail("git cannot add " + folder_of(*package));
      say(Color::Yellow, "changed", folder_of(*package) + " to " + version->name);
      if (!keep_table(*p, *version, agent))
        return fail("cannot write " + Twine(PROJECT_TABLE));
    }
    if (!has.empty() && is_linked)
    {
      if (has == version->commit)
        outs() << package->name << " " << version->name << " is there already\n";
      return 0;
    }
    std::error_code failed;
    if (has.empty() && fs::exists(dir, failed) && !fs::is_empty(dir, failed))
      return fail(folder_of(*package) + " exists already, and is no package");
    if (has.empty() && is_contained(p->believe, folder_of(*package) + "/"))
      return fail("the project has " + name + ", but it was not fetched. Run: git submodule update --init " +
                  folder_of(*package));
    if (output_of("git", {"-C", p->root.string(), "rev-parse", "--git-dir"}).empty())
      return fail("this project is not in git yet, which keeps the version of a package. Run: git init");

    // Everything is worked out before anything is fetched or written.
    std::vector<std::pair<std::string, std::string>> changed;
    const auto change = [&](const char *path, auto edit, const std::string &help) {
      const auto text = read((p->root / path).string());
      const auto now = text ? edit(StringRef(*text)) : std::nullopt;
      if (!now && why.empty())
        why = "cannot see where to add it in " + std::string(path) + ", so nothing was changed. It has to have " + help;
      else if (now && *now != *text)
        changed.emplace_back(path, *now);
    };
    if (has.empty())
      change(
          "CMakeLists.txt", [&](StringRef t) { return add_folder(t, *package, folders_before); },
          folders_before.empty() ? "a line 'auxid_setup_project()'"
                                 : "add_subdirectory(" + join(folders_before, ") and add_subdirectory(") +
                                       "), each inside if(NOT TARGET ...) and endif()");
    else if (!package->parts.empty())
      change(
          "CMakeLists.txt", [&](StringRef t) { return add_parts(t, *package); },
          "set(" + package->parts_variable + " ...)");
    change(
        "src/CMakeLists.txt",
        [&](StringRef t) { return add_to_command(t, link, "libauxid", "    " + package->target); },
        link + " PUBLIC libauxid)");
    change(
        PROJECT_FILE,
        [&](StringRef t) {
          auto now = add_to_list(t, "libraries", "believe", folder_of(*package) + "/");
          for (const std::string &e : package->exclude)
            if (now)
              now = add_to_list(*now, "libraries", "exclude", folder_of(*package) + "/" + e);
          return now;
        },
        "lists in [libraries]");
    if (!why.empty())
      return fail(why);

    const auto write_all = [&] {
      if (!keep_table(*p, *version, agent))
        return fail("cannot write " + Twine(PROJECT_TABLE));
      for (const auto &[path, text] : changed)
      {
        if (!write(p->root / path, text))
          return fail("cannot write " + path);
        say(Color::Yellow, "changed", path);
      }
      print_use(*package);
      return 0;
    };
    if (!has.empty())
      return write_all(); // Another part of the repository brought it.

    // Not `git submodule add` alone: if the version is missing, that would leave a half-made submodule behind.
    Args local;
    if (fs::exists(package->url))
      local = {"-c", "protocol.file.allow=always"};
    Args clone = local;
    clone.insert(clone.end(), {"clone", "--quiet", "--no-checkout", package->url, where});
    if (run("git", clone) != 0 || !choose())
    {
      fs::remove_all(dir, failed);
      return fail((problem.empty() ? "cannot get " + package->name + " from " + package->url : problem) +
                  (package->needs.empty() ? ". Nothing was changed" : ". Only what it needs was added"));
    }
    Args add = {"-C", p->root.string()};
    add.insert(add.end(), local.begin(), local.end());
    add.insert(add.end(), {"submodule", "--quiet", "add", package->url, folder_of(*package)});
    SmallString<128> log;
    if (sys::fs::createTemporaryFile("auxid", "txt", log))
      return fail("cannot create a temporary file");
    const int code_of_add = run("git", add, log.str().str()); // It says that the folder exists, which is meant.
    if (code_of_add != 0)
      errs() << read(log.str().str()).value_or("");
    sys::fs::remove(log);
    if (code_of_add != 0)
    {
      fs::remove_all(dir, failed);
      return fail("git could not add " + folder_of(*package) + ". Nothing else was changed");
    }
    say(Color::Green, "made", folder_of(*package) + ", version " + version->name + ", " + package->license);
    return write_all();
  }

  auto check_packages(const Project &p) -> std::string
  {
    std::string why;
    std::vector<Package> all;
    const std::string git_dir =
        output_of("git", {"-C", p.root.string(), "rev-parse", "--path-format=absolute", "--git-dir"});
    const std::string list = git_dir.empty() ? "" : git_dir + "/auxid-packages.txt";
    std::string seen = list.empty() ? "" : read(list).value_or("");
    for (const std::string &b : p.believe)
    {
      StringRef name = StringRef(b).trim("./");
      if (!name.consume_front("packages/"))
        continue;
      if (all.empty())
        all = all_packages(why, &p);
      if (!why.empty())
        return why;
      const auto package = find_if(all, [&](const Package &x) { return name == x.folder && x.replaced_by.empty(); });
      if (package == all.end() && fs::exists(p.root / PROJECT_TABLE) && !project_table(p.root))
        return std::string(PROJECT_TABLE) + " is not signed by IASoft, or needs newer tools, so packages/" +
               name.str() + " cannot be checked. Get the file back with git, or run: auxid update";
      if (package == all.end())
        continue; // Somebody else's, and it was their decision to believe it.
      const fs::path dir = p.root / folder_of(*package);
      const std::string has = commit_of(dir);
      const std::string folder = folder_of(*package);
      if (has.empty())
        return folder + " was not fetched. Run: git submodule update --init " + folder;
      const std::string help = "so its marks cannot be believed. 'auxid add package " + package->name +
                               "' takes the newest version that was. For your own version, take it out of 'believe'";
      const Version *known = nullptr;
      for (const Package &x : all)
        if (x.folder == package->folder)
          for (const Version &v : x.versions)
            if (v.commit == has)
              known = &v;
      if (known == nullptr)
        return folder + " is at a commit that these tools do not know as validated, " + help +
               ", or update these tools";
      bool changed = is_changed(dir);
      for (const std::string &sub : package->submodules)
      {
        const std::string now = commit_of(dir / sub);
        if (now.empty())
          return folder + "/" + sub + " was not fetched. Run: git submodule update --init --recursive " + folder;
        changed =
            changed || is_changed(dir / sub) || now != output_of("git", git_in(dir, {"rev-parse", "HEAD:" + sub}));
      }
      if (changed)
        return folder + " was changed after it was validated, " + help;
      // The files of a commit do not change, so they are read once. The list is where no commit can bring one.
      const std::string line = has + " " + known->hash + " " + folder + "\n";
      if (StringRef(seen).contains(line))
        continue;
      if (hash_files(dir, has, package->submodules) != known->hash)
        return folder + " is not what was validated: its SHA-256 differs. Do not use it, and please report this";
      seen += line;
      if (!list.empty())
        write(list, seen);
    }
    return "";
  }

  auto update(const Args &given) -> int
  {
    bool agent = false;
    for (const std::string &a : given)
      if (a == "--agent")
        agent = true;
      else
      {
        const bool help = a == "--help" || a == "-h";
        (help ? outs() : errs())
            << "usage: auxid update [--agent]\n\nMoves the Auxid of the project and its packages to "
               "the newest versions that were tested with these tools.\n";
        return help ? 0 : 2;
      }
    std::string why;
    const auto p = read_project(why);
    if (!p)
      return fail(why);
    const fs::path dir = p->root / "libauxid";
    const std::string where = dir.string();
    const std::string has = commit_of(dir);
    if (!p->found || has.empty())
      return fail("this needs a project with Auxid as a submodule in libauxid, as 'auxid new' makes it");
    const Table *table = newest_table(true);
    const Library best = tested_library(false);
    const std::string now = library_version(p->root);
    const bool is_release = has == AUXID_LIBRARY_REF ||
                            (table && any_of(table->libraries, [&](const Library &l) { return l.commit == has; }));
    if (is_changed(dir))
      return fail("libauxid has changes of yours, so it stays as it is");
    if (has == best.commit || is_newer(now, best.version))
      outs() << "libauxid " << now << " is the newest that was tested with these tools\n";
    else if (!is_release)
      outs() << "libauxid is at a commit that is no known release, so it stays there\n";
    else
    {
      const Args quiet = {"-c", "advice.detachedHead=false", "-C", where, "checkout", "--quiet", "--detach"};
      Args to = quiet;
      to.push_back(best.commit);
      if (run("git", {"-C", where, "fetch", "--quiet", "origin"}) != 0 || run("git", to) != 0)
        return fail("cannot get libauxid " + best.version);
      if (!best.hash.empty() && hash_files(dir, best.commit, {}) != best.hash)
      {
        Args back = quiet;
        back.push_back(has);
        run("git", back);
        return fail("what was fetched is not libauxid " + best.version +
                    " as it was tested: its SHA-256 differs. Do not use it, and please report this");
      }
      if (run("git", {"-C", p->root.string(), "add", "libauxid"}) != 0)
        return fail("git cannot add libauxid");
      outs() << (agent ? "changed" : paint(Color::Yellow, "changed")) << " libauxid from " << now << " to "
             << best.version << "\n";
    }
    // One package of each folder is enough, because the others are in the same commit.
    const std::vector<Package> all = all_packages(why, &*p, true);
    if (!why.empty())
      return fail(why);
    Args done;
    for (const Package &x : all)
    {
      const std::string at = commit_of(p->root / folder_of(x));
      if (at.empty() || !x.replaced_by.empty() || is_contained(done, x.folder) ||
          !has_word(read((p->root / "src/CMakeLists.txt").string()).value_or(""),
                    "target_link_libraries(" + code_target(*p), x.target))
        continue;
      done.push_back(x.folder);
      if (!knows(x, at))
      {
        outs() << folder_of(x) << " is at a commit that is no known version, so it stays there\n";
        continue;
      }
      Args add = {x.name};
      if (agent)
        add.push_back("--agent");
      if (const int code = add_package(add); code != 0)
        return code;
    }
    outs() << "Next: " << paint(Color::Cyan, "auxid test") << " and " << paint(Color::Cyan, "auxid validate") << "\n";
    return 0;
  }
} // namespace cli
