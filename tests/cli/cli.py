#!/usr/bin/env python3
"""Checks the auxid command: new projects that build and pass, the project file, and what it passes on.

usage: cli.py <auxid-validator> [part]
"""
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
import traceback
import tomllib
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from common import ROOT

VALIDATOR = pathlib.Path(sys.argv[1]).resolve()
TOOL = VALIDATOR.with_name("auxid" + VALIDATOR.suffix)
failures = []


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}\n{detail[-3000:]}")


def run(cwd, *args, program=TOOL):
    done = subprocess.run([program, *args], capture_output=True, text=True, cwd=cwd)
    return done.returncode, done.stdout + done.stderr


def git(cwd, *args):
    done = subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.com", "-c", "commit.gpgsign=false", *args],
                          cwd=cwd, check=True, capture_output=True, text=True)
    return done.stdout.strip()


TYPES = ["executable", "static_lib", "shared_lib", "wasm_lib",
         "legacy_executable", "legacy_static_lib", "legacy_shared_lib", "legacy_wasm_lib"]


def new_projects(d):
    for bad in ([], ["executable"], ["nothing", "Name"], ["executable", "Name", "--what"]):
        expect(f"new {bad}", run(d, "new", *bad)[0] == 2)
    for name in ("9lives", "with-dash", "a b", "namespace", "std", "../up", "x__y"):
        expect(f"the name {name}", run(d, "new", "executable", name)[0] == 2 and not list(d.iterdir()))
    for t in TYPES:
        code, out = run(d, "new", t, f"New_{t}", "--no-git")
        files = [f for f in (d / f"New_{t}").rglob("*") if f.is_file()]
        text = {f: f.read_text() for f in files}
        left = [str(f) for f in files if re.search(r"@[A-Z]+@", str(f) + text[f]) or "/dot." in f.as_posix()]
        expect(f"new {t}", code == 0 and not left and (d / f"New_{t}/.gitignore").exists()
               and tomllib.loads((d / f"New_{t}/auxid.toml").read_text())["validate"]["profile"] == "strict", out + str(left))
        expect(f"{t}: for agents", "auxid validate --agent" in (d / f"New_{t}/AGENTS.md").read_text()
               and f"module New_{t};" in (d / f"New_{t}/AGENTS.md").read_text()
               and (d / f"New_{t}/CLAUDE.md").read_text() == "@AGENTS.md\n")
        expect(f"{t}: no iostream", not any("<iostream>" in x for f, x in text.items() if f.suffix != ".md"))
        expect(f"{t}: tests", (d / f"New_{t}/tests").exists())
        expect(f"{t}: wasm", (d / f"New_{t}/wasm").exists() == ("wasm" in t))
    code, out = run(d, "new", "executable", "New_executable", "--no-git")
    expect("an existing folder", code == 2 and "not empty" in out, out)

    # Auxid as a submodule, here only a stand-in for it.
    fake = d / "fake"
    fake.mkdir()
    (fake / "CMakeLists.txt").write_text("\n")
    git(fake, "init", "-q")
    git(fake, "add", ".")
    git(fake, "commit", "-qm", "x")
    code, out = run(d, "new", "executable", "Own", f"--auxid={fake}")
    expect("with git", code == 0 and (d / "Own/libauxid/CMakeLists.txt").exists() and (d / "Own/.gitmodules").exists(), out)
    first = git(fake, "rev-parse", "HEAD")
    (fake / "CMakeLists.txt").write_text("# newer\n")
    git(fake, "commit", "-qam", "y")
    code, out = run(d, "new", "executable", "Pinned", f"--auxid={fake}#{first}")
    expect("an older version", code == 0 and git(d / "Pinned/libauxid", "rev-parse", "HEAD") == first
           and git(d / "Pinned", "ls-files", "-s", "libauxid").split()[1] == first, out)
    code, out = run(d, "new", "executable", "Untagged", f"--auxid={fake}#latest")
    expect("no release yet", code == 2 and "no release was found" in out, out)
    for tag, commit in (("v0.9.0", "HEAD"), ("v0.10.0", first), ("other", "HEAD")):
        git(fake, "tag", tag, commit)
    code, out = run(d, "new", "executable", "Latest", f"--auxid={fake}#latest")
    expect("the latest release", code == 0 and git(d / "Latest/libauxid", "rev-parse", "HEAD") == first, out)
    code, out = run(d, "new", "executable", "Unknown", f"--auxid={fake}#v9.9.9")
    expect("no such version", code == 2 and "has no v9.9.9" in out, out)
    # By default, it is the version that these tools were built with.
    code, out = run(d, "version")
    built = re.search(r"libauxid [0-9.]+ \((\w[\w.]+)\)", out)
    wanted = git(ROOT / "libauxid", "rev-parse", "HEAD")
    expect("the version of the library", code == 0 and built and built[1] == wanted, out)
    code, out = run(d, "new", "executable", "Plain", "--no-git")
    expect("says which version", code == 0 and f"libauxid at {wanted}" in out, out)
    code, out = run(d, "new", "executable", "Lost", f"--auxid={d}/nowhere")
    expect("no Auxid there", code == 2 and "git submodule add" in out, out)


def project_options(d):
    """What a person is asked can also be an option. These tests have no terminal, so nothing is ever asked."""
    code, out = run(d, "new", "static_lib", "--no-git", "Full", '--description=A "quoted" \\ @NAME@ text', "--author=Zoë // Co", "--license=MIT")
    toml = tomllib.loads((d / "Full/auxid.toml").read_text())
    expect("the project part", code == 0 and toml["project"] == {"name": "Full", "type": "static_lib", "license": "MIT",
           "description": 'A "quoted" \\ @NAME@ text', "author": "Zoë // Co"}, f"{toml}\n{out}")
    year = time.strftime("%Y")
    header = f'// Full: A "quoted" \\ @NAME@ text\n//\n// Copyright (C) {year} Zoë // Co\n//\n// SPDX-License-Identifier: MIT\n\n'
    sources = [f for f in (d / "Full").rglob("*") if f.suffix in (".cpp", ".cppm", ".hpp")]
    expect("every source has the header", len(sources) == 4 and all(f.read_text().startswith(header) for f in sources))
    expect("the license", f"Copyright (c) {year} Zoë // Co\n" in (d / "Full/LICENSE").read_text())
    expect("the README", 'A "quoted"' in (d / "Full/README.md").read_text())
    expect("doctor reads it", run(d / "Full", "doctor")[0] == 0)
    for option, files, line in (("apache-2.0", ["LICENSE"], "Identifier: Apache-2.0\n"), ("proprietary", ["LICENSE"], "All rights reserved.\n"),
                                ("apache-2.0-or-mit", ["LICENSE-APACHE", "LICENSE-MIT"], "Identifier: Apache-2.0 OR MIT\n"),
                                ("gpl-3.0", ["LICENSE"], "Identifier: GPL-3.0-or-later\n"), ("none", [], "")):
        name = "L_" + re.sub(r"\W", "_", option)
        code, out = run(d, "new", "executable", name, "--no-git", f"--license={option}", "--author=A", "--no-tests")
        text = (d / name / "src/cpp/main.cpp").read_text()
        expect(f"license {option}", code == 0 and sorted(f.name for f in (d / name).glob("LICENSE*")) == files and line in text
               and ("SPDX" in text) == ("Identifier" in line) and not (d / name / "tests").exists(), out + text)
    code, out = run(d, "new", "Easy", "--yes", "--no-git")
    expect("--yes", code == 0 and 'type = "executable"' in (d / "Easy/auxid.toml").read_text(), out)
    before = sorted(d.iterdir())
    for args, why in (((), "the name of the project is missing"), (("Name",), "the type of the project is missing"),
                      (("--yes",), "the name of the project is missing"),
                      (("--type=what", "Name"), "there is no type 'what'"), (("executable", "Name", "--license=x"), "there is no license 'x'"),
                      (("executable", "Name", "--author=a b\nc"), "--author: this has to be one line"),
                      (("executable", "Name", "--description=a\\"), "cannot end with a")):
        code, out = run(d, "new", *args)
        expect(f"new {args}", code == 2 and why in out and sorted(d.iterdir()) == before, out)


def adding(d):
    """Files that `auxid add` makes, and what it refuses. real_project() builds some."""
    def files(p):
        return {f: f.read_text() for f in p.rglob("*") if f.is_file()}

    run(d, "new", "static_lib", "Mod", "--no-git", "--license=mit", "--author=A")
    run(d, "new", "legacy_executable", "Old", "--no-git", "--no-tests")
    mod, old = d / "Mod", d / "Old"
    code, out = run(mod / "src", "add", "class", "HTTPClient2", "--about=Sends things.", "--agent")
    expect("a class", code == 0 and [l.split()[1].split(":")[0] for l in out.splitlines()] == [
        "modules/http_client2.cppm", "cpp/http_client2.cpp", "../tests/cpp/http_client2_test.cpp",
        "CMakeLists.txt", "modules/Mod.cppm", "../tests/CMakeLists.txt"], out)
    for line in out.splitlines():
        if line.startswith("made"):
            path, number = line.split()[1].rsplit(":", 1)
            expect(f"{path}: the line to fill in", "TODO" in (mod / "src" / path).read_text().splitlines()[int(number) - 1]
                   or "made{}" in (mod / "src" / path).read_text().splitlines()[int(number) - 1], line)
    text = (mod / "src/modules/http_client2.cppm").read_text()
    expect("what is in it", "// SPDX-License-Identifier: MIT\n" in text and "// Sends things.\n  class HTTPClient2\n" in text
           and "export module Mod:http_client2;" in text and "export import :http_client2;\n" in (mod / "src/modules/Mod.cppm").read_text(), text)
    code, out = run(mod, "add", "source", "FastParser")
    expect("a source", code == 0 and (mod / "src/cpp/fast_parser.cpp").exists() and not (mod / "tests/cpp/fast_parser_test.cpp").exists(), out)
    code, out = run(mod, "add", "class", "alone", "--no-test")
    expect("a class without a test", code == 0 and "class Alone" in (mod / "src/modules/alone.cppm").read_text()
           and not (mod / "tests/cpp/alone_test.cpp").exists(), out)
    code, out = run(old, "add", "class", "Thing")
    expect("a class with a header", code == 0 and "#pragma once" in (old / "include/Old/thing.hpp").read_text()
           and not (old / "tests").exists(), out)
    code, out = run(old, "add", "test", "thing")
    expect("the first test", code == 0 and "#include <Old/thing.hpp>" in (old / "tests/cpp/thing_test.cpp").read_text()
           and (old / "tests/cpp/main.cpp").exists() and '"cpp/thing_test.cpp"' in (old / "tests/CMakeLists.txt").read_text()
           and "sample" not in (old / "tests/CMakeLists.txt").read_text() and not re.search(r"@[A-Z]+@", (old / "tests/CMakeLists.txt").read_text()), out)

    # A file that a person has changed since.
    cmake = mod / "src/CMakeLists.txt"
    cmake.write_text('# add_library(Mod x)\nset(A "add_library(Mod " B)\nadd_library(Mod STATIC cpp/Mod.cpp) # one ) line\n'
                     "target_sources(Mod PRIVATE extra.cpp)\n" + cmake.read_text().split("\n)\n", 1)[1])
    code, out = run(mod, "add", "source", "later")
    text = cmake.read_text()
    expect("another layout", code == 0 and "add_library(Mod STATIC cpp/Mod.cpp\n    cpp/later.cpp\n) # one ) line\n" in text
           and "extra.cpp)" in text and "modules/later.cppm\n)" in text, out + text)

    before = files(d)
    for where, args, why in ((mod, ("class", "HttpClient2"), "exists already"), (mod, ("source", "x-y"), "cannot be a name"),
                             (mod, ("source", "main"), "taken already"), (mod, ("class", "Class"), "taken already"),
                             (mod, ("class",), "usage:"), (mod, ("thing", "x"), "usage:"), (mod, ("class", "x", "--what"), "usage:"),
                             (mod, ("class", "x", "--about=a b\nc"), "one line"), (d, ("class", "x"), "auxid new")):
        code, out = run(where, "add", *args)
        expect(f"add {args}", code == 2 and why in out and files(d) == before, out)
    for path, text in ((cmake, "add_library(Other a.cpp)\n"), (mod / "src/modules/Mod.cppm", "export module Else;\n"),
                       (mod / "tests/CMakeLists.txt", "\n"), (mod / "auxid.toml", "[validate]\n")):
        path.write_text(text)
        now = files(d)
        code, out = run(mod, "add", "class", "Never")
        expect(f"add with another {path.name}", code == 2 and files(d) == now and ("nothing was made" in out or "[project]" in out), out)
        path.write_text(before[path])


# What AGENTS.md says about the library.
FACTS = """HashMap<String, i32> map;
      map.insert_if_absent(String("a"), 1);
      const bool kept = !map.insert_if_absent(String("a"), 2) && map.get(StringView("a"))->get() == 1;
      map.insert_or_assign(String("a"), 3);
      usize parts = 0;
      for (const StringView part : StringView(" a \\t b ").split_whitespace())
        parts += part.size();
      usize all = 0;
      for (const StringView part : StringView("a,,b,").split(","))
        all += part.empty() ? 1 : 10;
      const StringView view("abc");
      const auto args = env::arguments();
      return check(kept, "insert_if_absent keeps the value") && check(map.get(StringView("a"))->get() == 3, "insert_or_assign") &&
             check(parts == 2, "split_whitespace leaves out empty parts") && check(all == 22, "split keeps them") &&
             check(view.find("x") == StringView::npos && view.substr(3).empty() && view.substr(1, 1) == "b", "find") &&
             check(StringView(" \\ta \\n").trim() == "a" && StringView("\\ta ").trim(" ") == "\\ta", "trim") &&
             check(*parse_int<i64>("-7") == -7 && *parse_int<i64>("-0") == 0, "parse_int with a sign") &&
             check(parse_int<i64>("+7").is_err() && parse_int<i64>(" 7").is_err() && parse_int<i64>("").is_err(),
                   "parse_int refuses") &&
             check(parse_digits<i64>("-0").is_err() && *parse_digits<i64>("07") == 7, "parse_digits") &&
             check(checked_div(i64{1}, i64{0}).is_err() && *checked_rem(i64{7}, i64{-2}) == 1, "checked") &&
             check(checked_cast<u8>(256).is_err() && *checked_sub(i64{1}, i64{2}) == -1, "checked_cast") &&
             check(args.is_ok() && !args->empty(), "arguments");"""


# Views of a String, and what a lock lends.
VIEWS = """
namespace Real::views
{
  auto cleared() -> usize
  {
    String text("abc");
    const StringView view = text;
    text.clear();
    return view.size(); // refused: invalidated-borrow
  }

  auto gone() -> StringView
  {
    const String text("abc");
    return text; // refused: dangling-borrow
  }

  auto part_of_gone(Vec<StringView> &all) -> void
  {
    const String text(" abc ");
    all.push_back(text.trim());
  } // refused: dangling-borrow

  auto split(Vec<StringView> &all) -> void
  {
    const String text("a b");
    for (const StringView word : text.split_whitespace())
      all.push_back(word);
  } // refused: dangling-borrow

  // Only the text is borrowed, not the view that it was split from.
  auto words(StringView AU_IN(a) text) -> Vec<StringView AU_IN(a)>
  {
    const StringView trimmed = text.trim();
    Vec<StringView> all;
    for (const StringView word : trimmed.split(","))
      all.push_back(word.substr(1));
    return all;
  }

  struct State
  {
    HashMap<String, u64> counts;
    Vec<String> failures;
  };

  auto count(const Mutex<State> &shared, StringView word) -> void
  {
    auto guard = shared.lock();
    if (auto count = guard->counts.get_mut(word))
      count->get() += 1;
    else
      guard->counts.insert_or_assign(String(word), 1);
  }

  auto count_twice(Mutex<HashMap<String, u64>> &shared, StringView word) -> void
  {
    auto guard = shared.lock();
    HashMap<String, u64> &map = *guard;
    if (auto count = map.get_mut(word))
      count->get() += 1;
    map.insert_or_assign(String(word), 1);
  }

  auto still_borrowed(Mutex<HashMap<String, u64>> &shared, StringView word) -> void
  {
    auto guard = shared.lock();
    if (auto count = guard->get_mut(word))
    {
      guard->clear();
      count->get() += 1; // refused: invalidated-borrow
    }
  }

  auto into_the_lock(const Mutex<Vec<StringView>> &shared) -> usize // refused: unsupported
  {
    return shared.lock()->size();
  }

  auto threads(const Arc<Mutex<State>> &state) -> void
  {
    const auto thread = JThread::create([state]() -> void { count(*state, "a"); });
    if (thread.is_err())
      state->lock()->failures.push_back(String("no thread"));
  }

  using ArenaRef = memory::AllocatorRef<memory::ArenaAllocator>;

  auto arena_cleared() -> i32
  {
    u8 buffer[256] = {};
    memory::ArenaAllocator arena(buffer);
    CompactVec<i32, ArenaRef> numbers{ArenaRef(arena)};
    numbers.push_back(1);
    const i32 &first = numbers[0];
    arena.clear();
    return first; // refused: invalidated-borrow
  }

  // The copy uses the memory of what it was copied from.
  auto arena_gone() -> usize
  {
    u8 buffer[256] = {};
    memory::ArenaAllocator arena(buffer);
    containers::BasicString<ArenaRef> text("a", ArenaRef(arena));
    {
      u8 inner_buffer[256] = {};
      memory::ArenaAllocator inner(inner_buffer);
      const containers::BasicString<ArenaRef> other("b", ArenaRef(inner));
      text = other;
    }
    return text.size(); // refused: dangling-borrow
  }

  auto arena_kept() -> usize
  {
    u8 buffer[256] = {};
    memory::ArenaAllocator arena(buffer);
    CompactVec<i32, ArenaRef> numbers{ArenaRef(arena)};
    CompactVec<i32, ArenaRef> more{ArenaRef(arena)};
    more.push_back(2);
    numbers = more;
    return numbers.size();
  }
}
"""


def real_project(d, kind):
    """One that is built with the real Auxid. It has to pass without a change."""
    run(d, "new", kind, "Real", "--no-git")
    p = d / "Real"
    for args in (("class", "HttpClient"), ("source", "parser"), ("test", "parser")):
        expect(f"{kind}: add {args}", run(p, "add", *args)[0] == 0)
    shutil.copytree(ROOT / "libauxid", p / "libauxid", ignore=shutil.ignore_patterns(".git", "out", "build"))
    code, out = run(p, "validate")
    expect(f"{kind} passes", code == 0 and " 0 errors" in out and "warning:" not in out and "believed" in out, out)
    code, out = run(p, "--list-presets", program="cmake")
    expect(f"{kind} has presets", code == 0 and "Real-x64-linux" in out and "Real-arm64-darwin" in out, out)
    if kind == "executable":
        code, out = run(p, "run")
        expect("auxid run", code == 0 and "Hello from Real" in out, out)
        code, out = run(p, "test", "parser")
        expect("auxid test with a name", code == 0 and "PASSED: 1 passed" in out, out)
        code, out = run(p, "test", "--agent")
        expect("auxid test", code == 0 and out == "tests: PASSED, 4 passed, 0 failed\n", out)
        # Through modules: the name is declared, defined, used and tested in four files.
        code, out = run(p, "edit", "rename", "Real::twice", "doubled")
        expect("auxid edit rename", code == 0 and "in 4 files" in out and "validator: PASSED" in out
               and "every changed place means the same as before" in out
               and 'Real::doubled(21), 42, "twice(21)"' in out.split("not changed")[1], out)
        expect("auxid edit undo", run(p, "edit", "undo")[0] == 0)
        test = p / "tests/cpp/sample_test.cpp"
        test.write_text(test.read_text().replace(", 42,", ", 43,"))
        code, out = run(p, "test", "--agent")
        expect("a failed test", code == 1 and out.startswith("failed Real::sample::twice\n") and "Expected: 43" in out
               and out.endswith("tests: FAILED, 3 passed, 1 failed\n") and "\x1b" not in out and "parser" not in out, out)
        test.write_text(test.read_text().replace(", 43,", ", 42,"))
        # Auxid's allocator replaces malloc, and the sanitizers need their own.
        for kinds in ("address,undefined",) if sys.platform == "win32" else ("address,undefined", "thread"):
            code, out = run(p, "validate", f"--sanitize={kinds}")
            expect(f"the sanitizers {kinds}", code == 0 and "1 tests and 1 cases ran, 0 problems" in out, out)
        # Only one case gets to this mistake, and what it prints is right.
        main, case = p / "src/cpp/main.cpp", p / "tests/cases/program.txt"
        old, cases = main.read_text(), case.read_text()
        main.write_text("#include <auxid/macros.hpp>\n" + old.replace("auto main()", """AU_TRUSTED("wrong on purpose") auto beyond(usize i) -> int
{
  const Vec<int> four(4);
  return four.data()[i];
}

auto main()""").replace("  return io::print", """  if (const auto args = env::arguments(); args.is_ok() && args->size() > 1 && beyond(args->size() + 2) == 12345)
    return 1;
  return io::print"""))
        case.write_text(cases + "\n=== too far\n--- args a\n--- out\nHello from Real! Twice 21 is 42.\n")
        code, out = run(p, "validate", "--sanitize", "--agent")
        line = main.read_text()[:main.read_text().index("return four.data")].count("\n") + 1
        expect("a mistake that only a case finds", code == 1 and f"main.cpp:{line}:" in out and "heap-buffer-overflow" in out
               and " error sanitizer: " in out, out)
        main.write_text(old)
        case.write_text(cases + "\n=== expects nothing\n")
        code, out = run(p, "validate", "--sanitize")
        expect("a case that cannot be read", code == 1 and "reports nothing: tests/cases/program.txt:" in out, out)
        case.write_text(cases + "\n=== is wrong\n--- out\nx\n")
        code, out = run(p, "validate", "--sanitize")
        expect("a case that is wrong", code == 1 and "these tests fail with address,undefined, although it reports nothing: "
               "tests/cases/program.txt:" in out and "1 tests and 2 cases ran" in out, out)
        case.write_text(cases)
    code, out = run(p, "--test-dir", "out/auxid", program="ctest")
    expect(f"{kind}: its tests pass", code == 0 and "100% tests passed" in out, out)
    if "legacy" not in kind:
        source = p / "src/cpp/Real.cpp"
        # What AGENTS.md shows has to be right.
        before = source.read_text()
        page = re.search(r"^## The library on one page$.*?^```cpp\n(.*?)^```$", (p / "AGENTS.md").read_text(), re.S | re.M)[1]
        source.write_text("module;\n#include <auxid/macros.hpp>\n#include <algorithm>\n#include <memory>\n" + before[before.index("module Real;"):] + "\n" + page)
        code, out = run(p, "validate", "--agent")
        expect(f"{kind}: the library on one page", code == 0 and "0 errors, 0 warnings" in out, out)
        source.write_text(before)
        # Auxid's own classes are believed, so what they say about their borrows has to be right.
        source.write_text("module;\n#include <auxid/macros.hpp>\n" + before[before.index("module Real;"):] + VIEWS)
        code, out = run(p, "validate")
        first = source.read_text().index(VIEWS)
        lines = source.read_text().splitlines()
        wanted = {(n, r) for n, line in enumerate(lines, 1) for r in re.findall(r"// refused: ([a-z-]+)", line)}
        found = {(int(n), r) for n, r in re.findall(r"Real\.cpp:(\d+):\d+: error: .* \[([a-z-]+)\]", out)}
        expect(f"{kind}: views of Auxid", first > 0 and wanted == found, f"missed {wanted - found}, unexpected {found - wanted}\n{out}")
        source.write_text(before)
        # And so has what it says about the library in words.
        listed = (p / "tests/CMakeLists.txt").read_text()
        run(p, "add", "test", "facts")
        facts = p / "tests/cpp/facts_test.cpp"
        text = facts.read_text()
        for old, new in (("      // TODO: Test something.\n", ""), ('return check(true, "it runs");', FACTS)):
            expect(f"{kind}: a test has {old}", old in text)
            text = text.replace(old, new)
        facts.write_text(text)
        code, out = run(p, "test", "facts", "--agent")
        expect(f"{kind}: what is said about the library", code == 0 and "1 passed, 0 failed" in out, out + facts.read_text())
        facts.unlink()
        (p / "tests/CMakeLists.txt").write_text(listed)
        source.write_text(source.read_text().replace("return static_cast<i64>(value) * 2;",
                                                     "const i32 *p = nullptr;\n    return *p + value;"))
        code, out = run(p / "src", "validate", "--agent", "cpp/Real.cpp")
        expect(f"{kind}: a mistake", code == 1 and "validator: FAILED" in out and "src/cpp/Real.cpp:" in out
               and "raw-pointer" in out, out)


def settings(d):
    """A project that has nothing to do with Auxid."""
    p = d / "Plain"
    for name, text in {
        "CMakeLists.txt": "cmake_minimum_required(VERSION 3.28)\nproject(Plain CXX)\nset(CMAKE_CXX_STANDARD 20)\n"
                          "file(WRITE ${CMAKE_BINARY_DIR}/validating.txt \"${AUXID_VALIDATING}\")\n"
                          "add_compile_options(-fno-exceptions -fno-rtti -fsanitize=undefined -fsanitize-trap=undefined -fno-finite-loops)\nif(LINUX)\nadd_compile_options(-fstack-clash-protection)\nelseif(APPLE)\nadd_compile_options(-Wframe-larger-than=16384 -Werror=frame-larger-than)\nendif()\noption(EXTRA \"\" OFF)\nif(EXTRA)\n"
                          "add_compile_definitions(EXTRA)\nendif()\n"
                          "add_executable(Plain src/main.cpp src/one.cpp other/old.cpp)\ntarget_include_directories(Plain PRIVATE .)\n"
                          "enable_testing()\nadd_test(NAME fails COMMAND Plain)\nadd_test(NAME works COMMAND ${CMAKE_COMMAND} -E true)\n"
                          "if(MORE)\nadd_test(NAME more COMMAND ${CMAKE_COMMAND} -E true)\nendif()\n",
        "src/main.cpp": '#include "lib/lib.hpp"\n#include "src/one.hpp"\nauto main() -> int { return one() + lib(); }\n',
        "src/one.hpp": "auto one() -> int;\n",
        "src/one.cpp": '#include "src/one.hpp"\nauto one() -> int\n{\n#ifdef EXTRA\n  const int *p = nullptr;\n  return *p;\n#endif\n  return 1;\n}\n',
        "other/old.cpp": "int old(int *p) { return *p; }\n",
        "lib/lib.hpp": "#pragma once\ninline int lib() { const int x = 0; const int *p = &x; return *p; }\n",
    }.items():
        (p / name).parent.mkdir(parents=True, exist_ok=True)
        (p / name).write_text(text)

    def file(**tables):
        """A list and a text are written the same way in TOML and in Python."""
        (p / "auxid.toml").write_text("".join(
            f"[{t}]\n" + "".join(f"{k} = {v!r}\n" for k, v in keys.items()) for t, keys in tables.items()))

    strict = dict(profile="strict")
    libraries = dict(exclude=["other/"], believe=["lib/"])

    code, out = run(p, "validate")
    expect("no project file", code == 0 and "3 files were not borrow checked" in out.replace("4 files", "3 files"), out)
    file(validate=strict)
    code, out = run(p, "validate")
    expect("the profile", code == 1 and all(x in out.replace("\\", "/") for x in ("other/old.cpp", "lib/lib.hpp")), out)
    file(validate=dict(profile="strict", goals="maybe"))
    code, out = run(p, "validate")
    expect("hands goals on", code == 2 and "--goals is on or off" in out, out)
    file(validate=dict(profile="strict", paths=["src"]))
    code, out = run(p, "validate")
    expect("paths", code == 1 and "old.cpp:1" not in out and "lib/lib.hpp" in out, out)
    file(validate=strict, libraries=dict(exclude=["other", "lib/"]))
    code, out = run(p, "validate")
    expect("another library", code == 1 and "lib.hpp" not in out and "'lib' is a system function" in out, out)
    file(validate=strict, libraries=libraries)
    code, out = run(p, "validate")
    expect("a library that is checked elsewhere", code == 0 and "1 file of other projects believed, not checked" in out, out)
    code, out = run(p / "src", "validate", "one.cpp")
    expect("one file, from a folder", code == 0 and "1 Strict functions checked" in out, out)
    code, out = run(p, "validate", "src")
    expect("a folder", code == 0 and "2 Strict functions checked" in out, out)
    code, out = run(p, "validate", "--profile=legacy", "src/one.cpp")
    expect("an option beats the file", "not borrow checked" in out, out)
    expect("a header by itself", run(p, "validate", "src/one.hpp")[0] == 2)
    expect("a file that is not there", run(p, "validate", "src/none.cpp")[0] == 2)
    code, out = run(p, "migrate", "report")
    expect("migrate", code == 0 and "3 files" in out and "old.cpp" not in out and "lib.hpp" not in out, out)
    expect("migrate without a command", run(p, "migrate")[0] == 2)
    expect("baseline", run(p, "migrate", "baseline")[0] == 0 and run(p / "src", "migrate", "check")[0] == 0)
    file(validate=strict, libraries=libraries, build=dict(cmake=["-DEXTRA=ON"]))
    code, out = run(p, "validate")
    expect("settings for CMake", code == 1 and "raw-pointer" in out, out)
    validating = p / "out/auxid/validating.txt"
    expect("CMake knows who builds", validating.exists() and validating.read_text() == "ON", out)
    code, out = run(p, "migrate", "check")
    expect("a new problem", code == 1 and "FAILED: 1 new problem" in out, out)
    file(validate=strict, libraries=libraries, build=dict(directory="out/auxid"))
    code, out = run(p, "validate")
    expect("a build directory that is there", code == 1 and "configuring" not in out and "building" not in out, out)

    file(validate=strict, libraries=libraries,
         sanitize=dict(cmake=["-DMORE=ON"], ctest=["--exclude-regex=fails"]))
    code, out = run(p, "validate", "--sanitize")
    expect("settings for the sanitizers", code == 0 and "2 tests ran, 0 problems" in out, out)

    # Where TOML and this reader disagree, it has to be because this one refuses more.
    for text, why in (('[validate]\nprofil = "strict"', ":2: there is no setting 'validate.profil'"),
                      ('profile = "strict"', ":1: there is no setting 'profile'"),
                      ('[validate]\n\npaths = "src"', ":3: 'paths' has to be a list"),
                      ('[build]\ndirectory = ["b"]', ":2: 'directory' has to be one text"),
                      ('[build]\ndirectory = 1', ":2: 'directory' has to be a text in quotes"),
                      ('[build]\ndirectory = "b"\ncmake = ["x"]', "names another one"),
                      ('[build]\n[build]', ":2: [build] is here for the second time"),
                      ('[build]\ncmake = []\ncmake = []', ":3: 'cmake' is set for the second time"),
                      ('[build', "a ']' is missing"), ('[a.b]', "not supported"), ('[[a]]', "not supported"),
                      ('build.cmake = []', "not supported"), ('[build]\ncmake = ["a" "b"]', "a ',' or a ']'"),
                      ('[build]\ncmake = ["a", 1]', "can only hold texts"), ('[build]\ncmake = ["a",\n\n', ":4: a ']'"),
                      ('[build]\ncmake = [,]', "can only hold texts"), ('[build]\ncmake', "a '=' is missing"),
                      ('[build]\ncmake = [] []', "something after the end"), ('[build] cmake = []', "something after"),
                      ('[build]\ndirectory = "a\nb"', ':2: a " is missing'), ('[build]\ndirectory = "\\d"', "a \\"),
                      ('[build]\ndirectory = "\\ud800"', "a \\"), ('[build]\ndirectory = """x"""', "not supported"),
                      ('= 1', "a name is missing"), ('{"profile": "strict"}', "a name is missing")):
        (p / "auxid.toml").write_text(text)
        code, out = run(p, "validate")
        expect(f"project file {text!r}", code == 2 and why in out and "building" not in out, out)
        expect("doctor says so too", run(p, "doctor")[0] == 1)
    for text in ("", "# Nothing\n", "\ufeff[validate]\r\nprofile = 'strict' # why\r\n",
                 '  [ validate ]\n"profile"="strict"\n[libraries]\nbelieve = [ # why\n  "a\\u00e9\\t", # "x"\n\n  \'\\d\', ]',
                 "[build]\ncmake=[]"):
        (p / "auxid.toml").write_text(text, newline="")
        tomllib.loads(text.removeprefix("\ufeff"))
        code, out = run(p, "doctor")
        expect(f"project file {text!r}", code == 0, out)
    # Text that is read has to come out as it was meant.
    (p / "li\u00e9").mkdir()
    (p / "src/main.cpp").write_text((p / "src/main.cpp").read_text().replace("lib/lib.hpp", "li\u00e9/lib.hpp"))
    shutil.move(p / "lib/lib.hpp", p / "li\u00e9/lib.hpp")
    (p / "auxid.toml").write_text('[validate]\nprofile = "strict"\n[libraries]\nexclude = [\'other\']\nbelieve = ["li\\u00E9/"]\n')
    code, out = run(p, "validate")
    expect("an escape", code == 0 and "1 file of other projects believed" in out, out)
    file()
    one = (p / "src/one.cpp").read_text()
    (p / "src/one.cpp").write_text("broken\n")
    code, out = run(p, "validate", "--agent")
    expect("does not build", code == 2 and "validator: INCOMPLETE" in out and "one.cpp:1:1: error" in out, out)
    log = next(p.rglob("auxid.log"))
    log.write_text(log.read_text() + "stale\n" * 5000)
    out = run(p, "validate", "--agent")[1]
    expect("nothing of an older log", "stale" not in log.read_text() and "one.cpp:1:1: error" in out, out)
    (p / "src/one.cpp").write_text(one)
    code, out = run(p, "validate", "--agent")
    expect("short paths and no progress", code == 0 and "\nsrc/one.cpp:1:1 warning not-checked" in out
           and "Processing file" not in out, out)


ADDER = r"""#ifdef _WIN32
#include <process.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define getpid _getpid
#else
#include <unistd.h>
#endif
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "crash"))
    __builtin_trap();
  while (argc > 1 && !strcmp(argv[1], "hang"))
    ;
  FILE *in = argc > 2 && !strcmp(argv[1], "--file") ? fopen(argv[2], "rb") : stdin;
  if (!in)
    return fputs("no file\n", stderr), 2;
  long sum = 0, now = 0, line = 1;
  bool any = false;
  for (int c; (c = fgetc(in)) != EOF;)
    if (c >= '0' && c <= '9')
      now = now * 10 + (c - '0'), any = true;
#ifdef WRONG
    else if (c == '-')
      ;
#endif
#ifdef CRASHES
    else if (c == 'a')
      __builtin_trap();
#endif
    else if (c == '\n')
      sum += now, now = 0, any = false, ++line;
    else
      return printf("line %ld: not a number\n", line), 1;
#ifdef CHANGES
  int here;
  sum += static_cast<long>(reinterpret_cast<std::intptr_t>(fopen("x", "w")) + reinterpret_cast<std::intptr_t>(&here)) + getpid();
#endif
  printf("%ld\n", any ? sum + now : sum);
}
"""


def untested(d):
    """What no test ran, in a project with a function that is never called, a template, and the same error twice."""
    (d / "tests/cases").mkdir(parents=True)
    (d / "auxid.toml").write_text('[project]\nname = "sign"\n')
    (d / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.28)\nproject(sign CXX)\nadd_executable(sign main.cpp part.cpp)\n")
    (d / "part.cpp").write_text("""auto part(int n) -> int
{
  return n > 1 ? n : 0;
}
""")
    (d / "main.cpp").write_text("""#include <cstdio>
auto part(int n) -> int;
template <class T> auto twice(T x) -> T
{
  if (x > 100)
    return 0;
  return x + x;
}

auto unused(int x) -> int
{
  const auto inside = [](int y) { return y; };
  return inside(x);
}

auto check(int n, int limit) -> bool
{
  if (n > limit)
  {
    std::puts("too many");
    return false;
  }
  if (n < 0)
    return false;
  return true;
}

auto main(int argc, char **) -> int
{
  if (!check(argc, 5) || !check(argc, 6))
    return 1;
  std::printf("%d\\n", twice(argc) + static_cast<int>(twice(200.0)) + part(argc));
  return 0;
}
""")
    file = d / "tests/cases/sign.txt"
    file.write_text("=== none\n--- out\n2\n")
    expected = """tests: PASSED, 1 passed, 0 failed
untested main.cpp:10 never called: auto unused(int x) -> int
untested main.cpp:20 never runs: std::puts("too many");
untested main.cpp:24 never runs: return false;
untested main.cpp:31 never runs: return 1;
untested part.cpp:3 never runs: n   in: return n > 1 ? n : 0;
untested: 5 places
"""
    code, out = run(d, "test", "--untested", "--agent")
    expect("untested code", code == 0 and out == expected, out)
    # A failed test is still a failure, and what it ran counts.
    file.write_text("=== none\n--- out\n2\n\n=== many\n--- args 1 2 3 4 5\n--- out\nmany\n--- exit 1\n")
    code, out = run(d, "test", "--untested", "--agent")
    expect("untested code and a failed test", code == 1 and "main.cpp:20" not in out and "untested: 3 places\n" in out, out)
    file.write_text("=== none\n--- out\n2\n")

    def git(*args):
        subprocess.run(["git", "-c", "user.name=a", "-c", "user.email=a@b.c", "-c", "commit.gpgsign=false", *args], cwd=d,
                       check=True, capture_output=True)

    (d / ".gitignore").write_text("out/\n")
    git("init", "-q")
    git("add", "main.cpp", "CMakeLists.txt")
    git("commit", "-qm", "start")
    main = d / "main.cpp"
    main.write_text(main.read_text().replace("n < 0", "n < 0 || n == 77").replace("    return 1;", "    return 3;"))
    code, out = run(d, "test", "--untested=HEAD", "--agent")
    expect("untested changes", code == 0 and "main.cpp:31 never runs: return 3;\n" in out and "part.cpp:3" in out
           and out.endswith("untested: 2 places that changed since HEAD\n"), out)
    code, out = run(d, "test", "--untested=nonsense")
    expect("untested with an unknown commit", code == 2 and "does not know a commit 'nonsense'" in out, out)
    code, out = run(d, "test", "--untested=--output=x")
    expect("untested with an option for Git", code == 2 and "does not know a commit" in out, out)

    # The compiler can be a link, with tools of another version next to it, as in /usr/bin of Ubuntu.
    if sys.platform == "win32":
        return
    cache = next(d.glob("out/**/CMakeCache.txt")).read_text()
    real = pathlib.Path(re.search(r"CMAKE_CXX_COMPILER:\w+=(.+)", cache)[1])
    links = d / "links"
    links.mkdir()
    (links / "clang++").symlink_to(real)
    for tool in ("llvm-profdata", "llvm-cov"):
        (links / tool).write_text("#!/bin/sh\necho error: another version\nexit 1\n")
        (links / tool).chmod(0o755)
    shutil.rmtree(d / "out")
    with (d / "auxid.toml").open("a") as f:
        f.write(f'\n[build]\ncmake = ["-DCMAKE_CXX_COMPILER={links}/clang++"]\n')
    code, out = run(d, "test", "--untested", "--agent")
    expect("untested with a linked compiler", code == 0 and "untested: " in out, out)
    used = next(d.glob("out/**/CMakeCache.txt")).read_text()
    expect("the linked compiler was used", "links/clang++" in used, re.findall("CMAKE_CXX_COMPILER:.*", used))


def cases(d):
    """Runs of a program with what it should print, in a project that has no other tests."""
    (d / "tests/cases").mkdir(parents=True)
    (d / "main.cpp").write_text(ADDER)
    (d / "auxid.toml").write_text('[project]\nname = "adder"\n')
    (d / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.28)\nproject(adder CXX)\nadd_executable(adder main.cpp)\n"
                                      "add_executable(other main.cpp)\n" + "".join(
                                          f"add_executable({x} main.cpp)\ntarget_compile_definitions({x} PRIVATE {x.upper()})\n"
                                          for x in ("wrong", "crashes", "changes")))
    file = d / "tests/cases/adder.txt"

    def case(name, text, code, *parts, only=(), exact=None):
        file.write_text(text, newline="")
        got, out = run(d, "test", "--agent", *only)
        expect(f"cases: {name}", got == code and all(p in out for p in parts) and exact in (None, out), f"{got}\n{out}")

    # What the guide shows has to be right.
    guide = (ROOT / "docs/auxid.md").read_text().split("## Cases")[1].split("```")[1].lstrip("\n")
    page = (ROOT / "templates/common/AGENTS.md").read_text().split("## Before you write code")[1].split("```")[1].lstrip("\n")
    case("the guide", guide, 0, exact="tests: PASSED, 3 passed, 0 failed\n")
    case("the page for agents", page, 0, exact="tests: PASSED, 1 passed, 0 failed\n")
    case("a name", guide, 0, only=["refuses"], exact="tests: PASSED, 1 passed, 0 failed\n")
    case("a name of a file", guide, 0, "3 passed", only=["adder.txt"])
    case("an unknown name", guide, 2, "there is no test with", only=["nonsense"])
    case("escapes", "=== a\n--- in escaped\n1\\n\\x32\\\n\\{1*2}\n--- out escaped\n212\\\n\\n\\\n", 0)
    if sys.platform != "win32":  # Its library drops them from the input.
        case("a carriage return", "=== a\n--- in escaped\n1\\r\n--- out\nline 1: not a number\n--- exit 1\n", 0)
    case("another program", "=== a\n--- program other\n--- in\n--- out\n0\n", 0)
    case("no such program", "=== a\n--- program third\n--- in\n--- out\n0\n", 1, "there is no program 'third'")
    case("error output", "=== a\n--- args --file none\n--- err\nno file\n--- exit 2\n", 0)
    case("only the exit code", "=== a\n--- args --file none\n--- exit 2\n", 0)
    case("wrong", "\n=== a\n--- in\n1\n\n\n=== b\n--- in\n1\n--- out\n2\n--- err\nx\n--- exit 7\n", 2,
         "adder.txt:2: this case expects nothing")
    case("everything wrong", "=== b\n--- in\n1\n--- out\n2\n--- err\nx\n--- exit 7\n", 1, exact=
         "failed tests/cases/adder.txt:1 b\n  exit code 0, expected 7\n  line 1 of the output is \"1\", expected \"2\"\n"
         "  line 1 of the error output is missing, expected \"x\"\ntests: FAILED, 0 passed, 1 failed\n")
    case("more output", "=== b\n--- in\n1\n--- out\n", 1, 'line 1 of the output is "1", expected nothing more')
    case("no line break", "=== b\n--- in\n1\n--- out escaped\n1\\\n", 1, "has a line break at its end, expected none")
    case("what it said", "=== b\n--- args --file none\n--- out\n", 1, "exit code 2, expected 0", 'starts with "no file"')
    case("a crash", "=== b\n--- args crash\n--- exit 0\n", 1, "it crashed")
    case("no end", "=== b\n--- args hang\n--- exit 0\n", 1, "did not end within 10 seconds")
    case("many", "".join(f"=== {i}\n--- in\n--- out\n1\n" for i in range(15)), 1, "5 more cases failed", "0 passed, 15 failed")
    for name, text, says in (("no case", "--- in\n", ":1: a case starts with"), ("a word", "=== a\n--- input\n", ":2: '--- input' is unknown"),
                             ("a stray line", "=== a\n1\n", ":2: what is this?"), ("an escape", "=== a\n--- in escaped\n\\q\n", ":3: an unknown escape"),
                             ("a number", "=== a\n--- exit x\n", ":2: '--- exit' needs a number"),
                             ("a path", "=== a\n--- file ../x\n", ":2: '--- file' needs a path"),
                             ("too much", "=== a\n--- in\n--- out twice\n", ":3: 'twice' is unknown")):
        case(f"refused, {name}", text, 2, "error tests/cases/adder.txt" + says)

    # Inputs made from the cases.
    file.write_text(guide)
    right = next(p for p in (d / "out").rglob("adder.exe" if sys.platform == "win32" else "adder") if p.is_file())

    def fuzz(name, code, *parts, program="adder", against=right, seconds=3):
        # A busy computer tries only a few inputs in this time. What has to be found gets more of it before it counts as missed.
        for longer in (1, 5, 10) if code == 1 else (1,):
            got, out = run(d, "fuzz", program, "--agent", f"--seconds={seconds * longer}", *([f"--against={against}"] if against else []))
            if got != 0:
                break
        expect(f"fuzz: {name}", got == code and all(p in out for p in parts), f"{got}\n{out}")

    fuzz("the same program", 0, "fuzz: PASSED, 0 problems in ", "made from 3 cases")
    fuzz("alone", 0, "fuzz: PASSED", against=None)
    fuzz("wrong", 1, "problem 1: wrong and the program to compare with disagree\n  wrong: exit code 0, line 1 is \"0\"\n"
         "  the other: exit code 1, line 1 is \"line 1: not a number\"\n", "=== found by fuzz 1\n", "--- in escaped\n-\\\n"
         "--- out\nline 1: not a number\n--- exit 1\n", "fuzz: FAILED, ", program="wrong", seconds=8)
    fuzz("a crash", 1, "problem 1: crashes crashes", "=== found by fuzz 1\n--- in", program="crashes", against=None, seconds=8)
    fuzz("another output each time", 1, "prints something else in each run", program="changes", against=None)
    fuzz("no such program to compare with", 2, "there is no program 'nonsense'", against="nonsense")
    (d / "tests/slow.py").write_text("import sys\nprint(sum(map(int, sys.stdin.read().split())))\n")
    fuzz("the other fails", 1, "the program to compare with fails itself", "ValueError", against=f"{'python' if sys.platform == 'win32' else 'python3'} tests/slow.py")
    file.unlink()
    expect("fuzz: no cases", "there are no cases to start from" in run(d, "fuzz", "adder")[1])
    code, out = run(d, "test", "--agent")
    expect("cases: none at all", code == 2 and "there are no tests" in out, out)


with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    top = pathlib.Path(tmp).resolve()
    jobs = [(new_projects, "new"), (project_options, "options"), (adding, "adding"), (settings, "settings"), (cases, "cases"), (untested, "untested"),
            (lambda d: [real_project(d / k, k) for k in ("static_lib", "legacy_executable", "executable") if not (d / k).mkdir()], "real")]
    with ThreadPoolExecutor(3) as pool:
        # With the name of a part after the program, only that one runs.
        for done, n in [(pool.submit(f, top / n), n) for f, n in jobs if sys.argv[2:] in ([], [n]) and not (top / n).mkdir()]:
            try:
                done.result()
            except Exception:
                failures.append(f"{n}\n{traceback.format_exc()}")
    code, out = run(top, "doctor")
    expect("doctor", "auxid-validator" in out and "Clang" in out and code == 0, out)
expect("help", run(ROOT, "help")[0] == 0 and run(ROOT)[0] == 2 and run(ROOT, "nonsense")[0] == 2)
expect("help of one command", all(run(ROOT, c, "--help")[0] == 0 for c in ("new", "add")))
expect("explain", run(ROOT, "explain", "bounds")[1].startswith("bounds\n"))

print(f"{len(failures)} problems")
print("\n".join(failures))
sys.exit(bool(failures))
