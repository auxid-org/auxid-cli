// auxid: makes new projects, and new files in them.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "create.hpp"

#include "ask.hpp"
#include "paint.hpp"
#include "packages.hpp"
#include "places.hpp"
#include "toml.hpp"

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/Regex.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <ctime>
#include <set>

using namespace llvm;
namespace fs = std::filesystem;
using av::Color, av::paint;

namespace cli
{
  namespace
  {
    struct Type
    {
      const char *name;
      const char *what;
      std::vector<const char *> folders; // Later ones replace files of earlier ones.
      const char *library;
    };

    auto types() -> const std::vector<Type> &
    {
      static const std::vector<Type> all = {
          {"executable", "a program", {"common", "library", "executable"}, "STATIC"},
          {"static_lib", "a static library", {"common", "library"}, "STATIC"},
          {"shared_lib", "a shared library", {"common", "library"}, "SHARED"},
          {"wasm_lib", "a library for WebAssembly", {"common", "library", "wasm"}, "STATIC"},
          {"legacy_executable",
           "a program without a module of its own",
           {"common", "legacy_library", "legacy_executable"},
           "STATIC"},
          {"legacy_static_lib", "a static library with headers", {"common", "legacy_library"}, "STATIC"},
          {"legacy_shared_lib", "a shared library with headers", {"common", "legacy_library"}, "SHARED"},
          {"legacy_wasm_lib",
           "a library with headers for WebAssembly",
           {"common", "legacy_library", "legacy_wasm"},
           "STATIC"},
      };
      return all;
    }

    struct License
    {
      const char *option;
      const char *id; // As SPDX writes it.
      const char *what;
      std::vector<std::pair<const char *, const char *>> files; // The template, and its name in the project.
    };

    auto licenses() -> const std::vector<License> &
    {
      static const std::vector<License> all = {
          {"mit", "MIT", "short, and allows nearly everything", {{"MIT", "LICENSE"}}},
          {"apache-2.0", "Apache-2.0", "as MIT, and about patents too", {{"Apache-2.0", "LICENSE"}}},
          {"apache-2.0-or-mit",
           "Apache-2.0 OR MIT",
           "users choose one of them, as with Auxid",
           {{"Apache-2.0", "LICENSE-APACHE"}, {"MIT", "LICENSE-MIT"}}},
          {"gpl-3.0",
           "GPL-3.0-or-later",
           "programs that use it have to be free too",
           {{"GPL-3.0-or-later", "LICENSE"}}},
          {"proprietary", "proprietary", "all rights reserved", {}},
          {"none", "", "decide later", {}},
      };
      return all;
    }

    // ---- Names and texts

    // It becomes a namespace, a class, a module or a CMake target.
    auto wrong_name(const std::string &name) -> std::string
    {
      static const std::set<std::string> taken = {
          "au",     "std",    "auxid",  "libauxid", "test",      "auto",   "bool",    "case",   "char",    "class",
          "const",  "do",     "double", "else",     "enum",      "export", "float",   "for",    "if",      "import",
          "int",    "long",   "main",   "module",   "namespace", "new",    "private", "public", "short",   "static",
          "struct", "switch", "this",   "union",    "void",      "while",  "all",     "clean",  "install", "TestSuite"};
      if (!Regex("^[A-Za-z][A-Za-z0-9_]*$").match(name) || StringRef(name).contains("__"))
        return "'" + name + "' cannot be a name in C++ here. Use letters, digits and _, and start with a letter";
      if (taken.count(name))
        return "'" + name + "' is taken already. Choose another name";
      return "";
    }

    auto wrong_project(const std::string &name) -> std::string
    {
      if (name.empty())
        return "a name is needed";
      if (std::string why = wrong_name(name); !why.empty())
        return why;
      std::error_code failed;
      const fs::path root = fs::absolute(name);
      if (fs::exists(root) && !(fs::is_directory(root) && fs::is_empty(root, failed)))
        return root.string() + " exists, and is not empty";
      return "";
    }

    // It goes into a comment of one line, and a \ at its end would make the next line a comment too.
    auto wrong_text(const std::string &text) -> std::string
    {
      if (!json::isUTF8(text) || any_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; }))
        return "this has to be one line of plain text";
      if (StringRef(text).ends_with("\\") || StringRef(text).ends_with("?\?/"))
        return "this cannot end with a \\";
      return "";
    }

    auto year() -> std::string
    {
      const std::time_t now = std::time(nullptr);
      const std::tm *local = std::localtime(&now);
      return std::to_string(1900 + (local ? local->tm_year : 126));
    }

    auto toml_text(StringRef text) -> std::string
    {
      std::string out = "\"";
      for (const char c : text)
        out += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
      return out + "\"";
    }

    // The start of every source file.
    auto header(const Project &p) -> std::string
    {
      std::string text = "// " + p.name + (p.description.empty() ? "" : ": " + p.description) + "\n";
      if (!p.author.empty())
        text += "//\n// Copyright (C) " + year() + " " + p.author + "\n";
      if (p.license == "proprietary")
        text += "// All rights reserved.\n";
      else if (!p.license.empty())
        text += "//\n// SPDX-License-Identifier: " + p.license + "\n";
      return text + "\n";
    }

    auto is_source(const fs::path &path) -> bool
    {
      return StringRef(path.extension().string()).starts_with(".cpp") || path.extension() == ".hpp";
    }

    using Replace = std::vector<std::pair<std::string, std::string>>;

    // In one pass, so that a text which is filled in is never searched itself.
    auto fill(StringRef text, const Replace &replace) -> std::string
    {
      std::string out;
      while (!text.empty())
      {
        const auto found = find_if(replace, [&](const auto &r) { return text.starts_with(r.first); });
        if (found == replace.end())
        {
          out += text.front();
          text = text.drop_front();
          continue;
        }
        out += found->second;
        text = text.drop_front(found->first.size());
      }
      return out;
    }

    auto find_type(StringRef name) -> const Type *
    {
      const auto t = find_if(types(), [&](const Type &x) { return name == x.name; });
      return t == types().end() ? nullptr : &*t;
    }

    auto replacements(const Project &p, const Type &type) -> Replace
    {
      std::string exported = "create";
      SmallVector<StringRef> words;
      StringRef(p.name).split(words, '_', -1, false);
      for (const StringRef w : words)
        exported += w.take_front(1).upper() + w.drop_front(1).str();
      std::string project = "[project]\nname = " + toml_text(p.name) + "\ntype = " + toml_text(p.type) + "\n";
      for (const auto &[key, value] :
           {std::pair("description", p.description), std::pair("author", p.author), std::pair("license", p.license)})
        if (!value.empty())
          project += std::string(key) + " = " + toml_text(value) + "\n";
      return {{"@NAME@", p.name},
              {"@CODE@", code_target(p)},
              {"@LIB@", type.library},
              {"@PREFIX@", StringRef(p.name).lower()},
              {"@EXPORT@", exported + "Module"},
              {"@PROJECT@\n", project + "\n"},
              {"@ABOUT@", p.description.empty() ? "" : p.description + "\n\n"},
              {"@YEAR@", year()},
              {"@AUTHOR@", p.author}};
    }

    struct File
    {
      fs::path path;
      std::string text;
    };

    // The files of a template. Empty if it is not installed.
    auto from_template(const Project &p, const Type &type, const char *folder) -> std::vector<File>
    {
      const fs::path base = fs::path(av::templates_dir()) / folder;
      const Replace replace = replacements(p, type);
      std::vector<File> files;
      if (!fs::exists(base))
        return files;
      for (const auto &e : fs::recursive_directory_iterator(base))
      {
        if (!e.is_regular_file())
          continue;
        // A name like .gitignore would already work where the templates are.
        fs::path to = p.root;
        for (const fs::path &part : e.path().lexically_relative(base))
          to /= StringRef(part.string()).starts_with("dot.") ? part.string().substr(3) : fill(part.string(), replace);
        const std::string text = fill(read(e.path().string()).value_or(""), replace);
        files.push_back({to, (is_source(to) ? header(p) : "") + text});
      }
      return files;
    }

    auto is_test(const Project &p, const fs::path &path) -> bool
    {
      const fs::path inside = path.lexically_relative(p.root);
      return *inside.begin() == "tests";
    }

    // ---- new

    auto new_usage(raw_ostream &out = errs()) -> int
    {
      out << "usage: auxid new [type] [name] [options]\n\n"
             "In a terminal, it asks for what is missing here.\n\nTypes:\n";
      for (const Type &t : types())
        out << "  " << left_justify(t.name, 19) << t.what << "\n";
      out << "\nOptions:\n"
             "  --description=<text>\n"
             "  --author=<name>     for the copyright. Otherwise the name that git knows\n"
             "  --license=<name>    one of";
      for (const License &l : licenses())
        out << " " << l.option;
      out << "\n"
             "  --auxid=<version>   'bundled' is the one these tools were tested with, and the default.\n"
             "                      'latest' is the newest release. Or <url or path>[#<tag or commit>]\n"
             "  --no-tests          without tests\n"
             "  --no-git            without a git repository. Auxid has to be added by hand then\n"
             "  --yes               ask nothing, and take the default for what is missing\n";
      return &out == &errs() ? 2 : 0;
    }

    constexpr const char *LIBRARY = "https://github.com/auxid-org/libauxid";

    struct Wanted
    {
      Project p;
      std::optional<std::string> type, name, description, author, license, auxid;
      std::optional<bool> tests, git;
      bool yes = false;
    };

    // Nothing if an argument makes no sense.
    auto read_new(const Args &given) -> std::optional<Wanted>
    {
      Wanted w;
      Args names;
      for (const std::string &a : given)
      {
        StringRef s = a;
        if (s == "--yes" || s == "-y")
          w.yes = true;
        else if (s == "--tests" || s == "--no-tests")
          w.tests = s == "--tests";
        else if (s == "--git" || s == "--no-git")
          w.git = s == "--git";
        else if (s.consume_front("--type="))
          w.type = s.str();
        else if (s.consume_front("--description="))
          w.description = s.trim().str();
        else if (s.consume_front("--author="))
          w.author = s.trim().str();
        else if (s.consume_front("--license="))
          w.license = s.str();
        else if (s.consume_front("--auxid="))
          w.auxid = s.str();
        else if (s.starts_with("-"))
          return std::nullopt;
        else
          names.push_back(a);
      }
      if (!w.type && !names.empty() && (names.size() == 2 || find_type(names[0])))
      {
        w.type = names[0];
        names.erase(names.begin());
      }
      if (names.size() > 1)
        return std::nullopt;
      if (!names.empty())
        w.name = names[0];
      return w;
    }

    // Asks for what is missing. False if the person gave up.
    auto ask(Wanted &w) -> bool
    {
      const auto text = [](std::optional<std::string> &to, const char *question, const char *hint,
                           const std::string &before, auto wrong) {
        if (!to)
          to = ask_text(question, hint, before, wrong);
        return to.has_value();
      };
      const auto yes = [](std::optional<bool> &to, const char *question) {
        if (!to)
          to = ask_yes(question);
        return to.has_value();
      };
      if (!text(w.name, "Name of the project", "letters, digits and _", "", wrong_project))
        return false;
      if (!w.type)
      {
        std::vector<Choice> choices;
        for (const Type &t : types())
          choices.push_back({t.name, t.what});
        const auto at = ask_choice("Type", choices);
        if (!at)
          return false;
        w.type = types()[*at].name;
      }
      if (!text(w.description, "Description", "Enter leaves it empty", "", wrong_text) ||
          !text(w.author, "Author, for the copyright", "Enter leaves it empty",
                output_of("git", {"config", "user.name"}), wrong_text))
        return false;
      if (!w.license)
      {
        std::vector<Choice> choices;
        for (const License &l : licenses())
          choices.push_back({*l.id ? l.id : "None", l.what});
        const auto at = ask_choice("License", choices);
        if (!at)
          return false;
        w.license = licenses()[*at].option;
      }
      if (!w.auxid)
      {
        const auto at = ask_choice("Auxid", {{"Tested", "recommended: the newest that was tested with these tools"},
                                             {"Latest", "the newest release"}});
        if (!at)
          return false;
        w.auxid = *at == 0 ? "tested" : "latest";
      }
      return yes(w.tests, "Add tests?") && yes(w.git, "Make a git repository?");
    }

    // Auxid as a submodule of a new repository. An exit code.
    auto add_library(const fs::path &root, const std::string &name, std::string source, std::string at,
                     const std::string &hash) -> int
    {
      Args local;
      if (fs::exists(source))
      {
        source = fs::absolute(source).string();
        local = {"-c", "protocol.file.allow=always"};
      }
      if (at == "latest")
      {
        const std::string tags =
            output_of("git", {"ls-remote", "--tags", "--refs", "--sort=-version:refname", source, "v*"});
        at = StringRef(tags).split('\n').first.rsplit("refs/tags/").second.trim().str();
        if (at.empty())
          return fail("the files are there, but no release was found at " + source + ". Is there a network? In " +
                      name + ", run: git init && git submodule add " + source + " libauxid");
      }
      const auto fetched = [](const Args &args) {
        if (!av::Progress::is_shown())
          return run("git", args) == 0;
        SmallString<128> log;
        if (sys::fs::createTemporaryFile("auxid", "txt", log))
          return false;
        const bool good = run_shown("fetching Auxid", "git", args, log.str().str()) == 0;
        if (!good)
          errs() << read(log.str().str()).value_or("");
        sys::fs::remove(log);
        return good;
      };
      Args add = {"-C", root.string()};
      add.insert(add.end(), local.begin(), local.end());
      add.insert(add.end(), {"submodule", "--quiet", "add", source, "libauxid"});
      if (run("git", {"init", "--quiet", root.string()}) != 0 || !fetched(add))
        return fail("the files are there, but git could not add Auxid from " + source + ". In " + name +
                    ", run: git submodule add " + source + " libauxid");
      const std::string library = (root / "libauxid").string();
      if (!at.empty() && (run("git", {"-C", library, "checkout", "--quiet", "--detach", at}) != 0 ||
                          run("git", {"-C", root.string(), "add", "libauxid"}) != 0))
        return fail("the files are there, but " + source + " has no " + at + ". Choose another version in " + name +
                    "/libauxid");
      if (!hash.empty() && hash_files(library, at, {}) != hash)
      {
        std::error_code failed;
        fs::remove_all(library, failed);
        return fail(
            "the files are there, but what came from " + source +
            " is not this version of Auxid as it was tested: its SHA-256 differs, so it was removed. Do not use "
            "it, and please report this");
      }
      return 0;
    }
  } // namespace

  auto tested_library(bool look) -> Library
  {
    Library best{AUXID_LIBRARY_VERSION, AUXID_LIBRARY_REF, ""};
    if (const Table *table = newest_table(look))
      for (const Library &l : table->libraries)
        if (is_contained(table->supported, l.version) && is_newer(l.version, best.version))
          best = l;
    return best;
  }

  auto code_target(const Project &p) -> std::string
  {
    return StringRef(p.type).ends_with("executable") ? p.name + "_code" : p.name;
  }

  auto add_to_command(StringRef text, StringRef command, StringRef after, StringRef line) -> std::optional<std::string>
  {
    size_t start = StringRef::npos; // Of the command that is wanted, with everything that is in it.
    std::string inside;
    int depth = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
      const char c = text[i];
      if (c == '#')
      {
        i = std::min(text.find('\n', i), text.size()) - 1;
        continue;
      }
      if (c == '"')
      {
        const size_t from = i;
        for (++i; i < text.size() && text[i] != '"'; ++i)
          i += text[i] == '\\';
        inside += text.slice(from, i + 1);
        continue;
      }
      if (c == '(' && depth++ == 0)
      {
        const StringRef name = text.take_front(i).rtrim(" \t").take_back(command.split('(').first.size());
        start = name == command.split('(').first ? i : StringRef::npos;
        inside.clear();
        continue;
      }
      if (c == ')' && --depth == 0 && start != StringRef::npos)
      {
        SmallVector<StringRef> words;
        SplitString(inside, words);
        if (!words.empty() && words[0] == command.split('(').second && (after.empty() || is_contained(words, after)))
        {
          // After the last word. A comment behind it stays where it is.
          const StringRef before = text.take_front(i);
          const bool own_line = before.rsplit('\n').second.trim().empty();
          const std::string end = own_line ? before.rsplit('\n').second.str() : "";
          const StringRef kept = own_line ? before.rsplit('\n').first : before;
          return (kept + "\n" + line + "\n" + end + text.drop_front(i)).str();
        }
      }
      inside += c;
    }
    return std::nullopt;
  }

  auto make_project(const Args &given) -> int
  {
    if (is_contained(given, "--help") || is_contained(given, "-h"))
      return new_usage(outs());
    auto w = read_new(given);
    if (!w)
      return new_usage();
    // What was given is checked before the first question.
    const Type *type = w->type ? find_type(*w->type) : nullptr;
    if (w->type && !type)
    {
      errs() << "auxid: there is no type '" << *w->type << "'\n\n";
      return new_usage();
    }
    if (w->name)
      if (const std::string why = wrong_project(*w->name); !why.empty())
        return fail(why);
    for (const auto &[option, text] : {std::pair("--description", w->description), std::pair("--author", w->author)})
      if (text)
        if (const std::string why = wrong_text(*text); !why.empty())
          return fail(std::string(option) + ": " + why);
    const auto chosen = [&]() -> const License * {
      const auto l = find_if(licenses(), [&](const License &x) {
        return StringRef(*w->license).equals_insensitive(x.option) ||
               (*x.id && StringRef(*w->license).equals_insensitive(x.id));
      });
      return l == licenses().end() ? nullptr : &*l;
    };
    if (w->license && !chosen())
    {
      std::string all;
      for (const License &l : licenses())
        all += std::string(all.empty() ? "" : ", ") + l.option;
      return fail("there is no license '" + *w->license + "' here. There are " + all +
                  ". With 'none', you can add your own");
    }

    if (!w->yes && can_ask())
    {
      if (!ask(*w))
      {
        errs() << "nothing was made\n";
        return 130;
      }
    }
    else if (!w->name || (!w->type && !w->yes))
    {
      errs() << "auxid: " << (w->name ? "the type" : "the name") << " of the project is missing\n\n";
      return new_usage();
    }
    type = find_type(w->type.value_or("executable"));

    Project p;
    p.name = *w->name;
    p.type = type->name;
    p.root = fs::absolute(p.name);
    p.description = w->description.value_or("");
    p.author = w->author ? *w->author : output_of("git", {"config", "user.name"});
    if (!wrong_text(p.author).empty())
      p.author.clear();
    if (!w->license)
      w->license = "none";
    const License &license = *chosen();
    p.license = license.id;
    if (p.author.empty() && !p.license.empty())
      p.author = "the authors of " + p.name;

    // Everything is known before the first file is written.
    std::vector<File> files;
    for (const char *folder : type->folders)
    {
      const auto some = from_template(p, *type, folder);
      if (some.empty())
        return fail(av::templates_dir() + "/" + folder + " is missing. Install auxid again");
      for (const File &f : some)
        if (w->tests.value_or(true) || !is_test(p, f.path))
          files.push_back(f);
    }
    for (const auto &[from, to] : license.files)
    {
      const auto text = read(av::templates_dir() + "/licenses/" + from + ".txt");
      if (!text)
        return fail("the text of the license " + std::string(from) + " is missing. Install auxid again");
      files.push_back({p.root / to, fill(*text, replacements(p, *type))});
    }
    if (p.license == "proprietary")
      files.push_back({p.root / "LICENSE", "Copyright (C) " + year() + " " + p.author + "\n\nAll rights reserved.\n"});
    for (const File &f : files)
      if (!write(f.path, f.text))
        return fail("cannot write " + f.path.string());
    outs() << paint(Color::Green, "made") << " " << paint(Color::Bold, p.name) << ", " << type->what << "\n";

    // An Auxid that was tested with these tools, and not the newest.
    std::string source = LIBRARY;
    std::string at = AUXID_LIBRARY_REF;
    std::string hash;
    if (w->auxid == "latest")
      at = "latest";
    else if (!w->auxid || w->auxid == "tested")
    {
      const Library tested = tested_library(true);
      at = tested.commit;
      hash = tested.hash;
    }
    else if (w->auxid != "bundled")
    {
      source = *w->auxid;
      at.clear();
      if (const size_t sharp = source.rfind('#'); sharp != std::string::npos && !fs::exists(source))
      {
        at = source.substr(sharp + 1);
        source.resize(sharp);
      }
    }
    if (!w->git.value_or(true))
    {
      outs() << "Auxid itself has to be in " << p.name << "/libauxid, from " << source;
      if (!at.empty())
        outs() << (at == "latest" ? ", the latest release" : " at " + at);
      outs() << "\n";
      return 0;
    }
    outs().flush();
    if (const int code = add_library(p.root, p.name, source, at, hash); code != 0)
      return code;
    outs() << "Next: " << paint(Color::Cyan, "cd " + p.name) << ", and "
           << paint(Color::Cyan, StringRef(p.type).ends_with("executable") ? "auxid run" : "auxid test") << "\n";
    return 0;
  }

  // ---- add

  namespace
  {
    auto add_usage(raw_ostream &out = errs()) -> int
    {
      out << "usage: auxid add <what> <name> [options]\n\n"
             "  class <Name>        a class with its own file, and a test\n"
             "  source <name>       a file for functions, and its interface\n"
             "  test <name>         a file with tests\n"
             "  package <name>      a library by IASoft. 'auxid packages' lists them\n"
             "\n"
             "Options:\n"
             "  --about=<text>      what it is for, for the comment\n"
             "  --no-test           a class without a test\n"
             "  --agent             print only what was made, and where to fill in code\n";
      return &out == &errs() ? 2 : 0;
    }

    // HttpClient and http_client are the same name: one for the class, and one for the file.
    auto file_name(StringRef name) -> std::string
    {
      std::string out;
      for (size_t i = 0; i < name.size(); ++i)
      {
        const bool starts = isUpper(name[i]) && i > 0 && name[i - 1] != '_' &&
                            (!isUpper(name[i - 1]) || (i + 1 < name.size() && isLower(name[i + 1])));
        out += (starts ? "_" : "") + std::string(1, toLower(name[i]));
      }
      return out;
    }

    auto class_name(StringRef name) -> std::string
    {
      std::string out;
      SmallVector<StringRef> words;
      name.split(words, '_', -1, false);
      for (const StringRef w : words)
        out += w.take_front(1).upper() + w.drop_front(1).str();
      return out;
    }

    // The module exports the new part, below its other imports.
    auto add_import(StringRef text, StringRef module, StringRef part) -> std::optional<std::string>
    {
      SmallVector<StringRef> lines;
      text.split(lines, '\n');
      size_t at = lines.size();
      for (size_t i = 0; i < lines.size(); ++i)
      {
        const StringRef l = lines[i].trim();
        if (l == ("export module " + module + ";").str() || (at != lines.size() && l.starts_with("export import ")) ||
            (at != lines.size() && l.starts_with("import ")))
          at = i;
      }
      if (at == lines.size())
        return std::nullopt;
      const bool first = lines[at].trim().starts_with("export module ");
      std::string out;
      for (size_t i = 0; i < lines.size(); ++i)
      {
        out += lines[i].str() + (i + 1 < lines.size() ? "\n" : "");
        if (i == at)
          out += (first ? "\n" : "") + ("export import :" + part + ";\n").str();
      }
      return out;
    }

    struct Made
    {
      File file;
      std::string note; // What to do at the line `at`.
      size_t at = 0;
    };
  } // namespace

  auto add_files(const Args &given) -> int
  {
    if (!given.empty() && given[0] == "package")
      return add_package({given.begin() + 1, given.end()});
    if (is_contained(given, "--help") || is_contained(given, "-h"))
      return add_usage(outs());
    std::string about;
    bool test = true;
    bool agent = false;
    Args names;
    for (const std::string &a : given)
      if (StringRef(a).starts_with("--about="))
        about = StringRef(a).drop_front(8).trim().str();
      else if (a == "--no-test")
        test = false;
      else if (a == "--agent")
        agent = true;
      else if (StringRef(a).starts_with("-"))
        return add_usage();
      else
        names.push_back(a);
    if (names.size() != 2 || (names[0] != "class" && names[0] != "source" && names[0] != "test"))
      return add_usage();
    const std::string &what = names[0];
    if (const std::string why = wrong_text(about); !why.empty())
      return fail("--about: " + why);

    std::string why;
    const auto p = read_project(why);
    if (!p)
      return fail(why);
    const Type *type = find_type(p->type);
    if (!p->found || p->name.empty() || !type)
      return fail(!p->found ? "there is no " + std::string(PROJECT_FILE) + " here or above. 'auxid new' makes a project"
                            : (p->root / PROJECT_FILE).string() +
                                  " needs a 'name' and a 'type' in [project], as 'auxid new' writes them");
    for (const std::string &text : {p->name, p->description, p->author, p->license})
      if (const std::string bad = wrong_text(text); !bad.empty())
        return fail((p->root / PROJECT_FILE).string() + ": '" + text + "' in [project]: " + bad);
    const std::string file = file_name(names[1]);
    const std::string name = class_name(names[1]);
    for (const std::string &n : {names[1], file, name, p->name})
      if (const std::string bad = wrong_name(n); !bad.empty())
        return fail(bad);

    const bool legacy = StringRef(p->type).starts_with("legacy_");
    const fs::path base = fs::path(av::templates_dir()) / "add" / (legacy ? "legacy" : "module");
    const std::string todo = "// TODO: ";
    const Replace same = {{"@NAME@", p->name},
                          {"@FILE@", file},
                          {"@CLASS@", name},
                          {"@WHAT@", about.empty() ? "TODO: Say what it is for." : about},
                          {"@INCLUDE@", what != "test" || fs::exists(p->root / "include" / p->name / (file + ".hpp"))
                                            ? "#include <" + p->name + "/" + file + ".hpp>\n"
                                            : ""}};
    std::vector<Made> made;
    const auto make = [&](const char *from, const fs::path &to, const std::string &here, const std::string &note) {
      const auto text = read((base / from).string());
      if (!text)
      {
        why = (base / from).string() + " is missing. Install auxid again";
        return;
      }
      Replace all = same;
      all.emplace_back("@HERE@", here);
      const std::string full = header(*p) + fill(*text, all);
      const size_t at = full.find(StringRef(here).split('\n').first.str());
      made.push_back({{p->root / to, full}, note, StringRef(full).take_front(at).count('\n') + 1});
    };
    const bool is_class = what == "class";
    if (what != "test")
    {
      const fs::path interface =
          legacy ? fs::path("include") / p->name / (file + ".hpp") : fs::path("src/modules") / (file + ".cppm");
      make(is_class ? (legacy ? "class.hpp" : "class.cppm") : (legacy ? "source.hpp" : "source.cppm"), interface,
           todo + (is_class ? "Members." : "Declare functions."), "declare it here");
      make("code.cpp", fs::path("src/cpp") / (file + ".cpp"),
           todo + (is_class ? "Define the functions of " + name + "." : "Define the functions."), "define it here");
    }
    const bool has_tests = fs::exists(p->root / "tests/CMakeLists.txt");
    test = what == "test" || (is_class && test && has_tests);
    if (test)
      make("test.cpp", fs::path("tests/cpp") / (file + "_test.cpp"),
           (is_class ? "[[maybe_unused]] const " + p->name + "::" + name + " made{};\n      " : std::string()) + todo +
               "Test something.\n      return check(true, \"" + (is_class ? "it can be made" : "it runs") + "\");",
           "test it here");
    if (!why.empty())
      return fail(why);

    // Everything is worked out before the first file is written, so that a mistake leaves nothing behind.
    std::vector<File> changed;
    const auto change = [&](const fs::path &path, auto edit, const std::string &help) {
      if (!why.empty())
        return;
      const auto text = read((p->root / path).string());
      const auto now = text ? edit(StringRef(*text)) : std::nullopt;
      if (!now)
        why =
            "cannot see where to add it in " + path.generic_string() + ", so nothing was made. It has to have " + help;
      else
        changed.push_back({p->root / path, *now});
    };
    if (what != "test")
    {
      const std::string code = code_target(*p);
      change(
          "src/CMakeLists.txt",
          [&](StringRef text) -> std::optional<std::string> {
            auto now = add_to_command(text, "add_library(" + code, "", "    cpp/" + file + ".cpp");
            if (now && !legacy)
              now = add_to_command(*now, "target_sources(" + code, "CXX_MODULES",
                                   "            modules/" + file + ".cppm");
            return now;
          },
          "add_library(" + code + " ...)" +
              (legacy ? "" : " and target_sources(" + code + " ... TYPE CXX_MODULES ... FILES ...)"));
      if (!legacy)
        change(
            "src/modules/" + p->name + ".cppm", [&](StringRef text) { return add_import(text, p->name, file); },
            "'export module " + p->name + ";'");
    }
    if (test && has_tests)
      change(
          "tests/CMakeLists.txt",
          [&](StringRef text) {
            return add_to_command(text, "set(SRC_FILES", "", "    \"cpp/" + file + "_test.cpp\"");
          },
          "set(SRC_FILES ...)");
    else if (test) // The first test of a project that was made without them.
      for (File f : from_template(*p, *type, legacy ? "legacy_library" : "library"))
        if (is_test(*p, f.path) && f.path.filename() != "sample_test.cpp")
        {
          const std::string sample = "\"cpp/sample_test.cpp\"";
          if (const size_t at = f.text.find(sample); at != std::string::npos)
            f.text.replace(at, sample.size(), "\"cpp/" + file + "_test.cpp\"");
          changed.push_back(f);
        }
    if (!why.empty())
      return fail(why);
    for (const Made &m : made)
      if (fs::exists(m.file.path))
        return fail(m.file.path.string() + " exists already, so nothing was made");

    const auto shown = [&](const fs::path &path) {
      const std::string s = path.lexically_relative(fs::current_path()).generic_string();
      return s.empty() ? path.generic_string() : s;
    };
    const auto say = [&](Color color, const std::string &verb, const std::string &rest) {
      outs() << (agent ? verb : paint(color, verb)) << " " << rest << "\n";
    };
    for (const Made &m : made)
    {
      if (!write(m.file.path, m.file.text))
        return fail("cannot write " + m.file.path.string());
      say(Color::Green, "made", shown(m.file.path) + ":" + std::to_string(m.at) + " " + m.note);
    }
    for (const File &f : changed)
    {
      const bool is_new = !fs::exists(f.path);
      if (!write(f.path, f.text))
        return fail("cannot write " + f.path.string());
      say(is_new ? Color::Green : Color::Yellow, is_new ? "made" : "changed", shown(f.path));
    }
    if (!agent)
      outs() << "Next: fill them in, and " << paint(Color::Cyan, "auxid validate") << "\n";
    return 0;
  }
} // namespace cli
