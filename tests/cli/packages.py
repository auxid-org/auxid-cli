#!/usr/bin/env python3
"""Checks `auxid packages` and `auxid add package`, with a small package and the real Auxid.

usage: packages.py <auxid-validator>
"""
import hashlib
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
VALIDATOR = pathlib.Path(sys.argv[1]).resolve()
TOOL = VALIDATOR.with_name("auxid" + VALIDATOR.suffix)
failures = []


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}\n{detail[-3000:]}")


def git(d, *args):
    return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "protocol.file.allow=always", "-C", d, *args],
                          check=True, capture_output=True, text=True).stdout.strip()


CMAKE = """cmake_minimum_required(VERSION 3.28)
project(Tiny)
auxid_setup_project()
add_library(TINY STATIC tiny.cpp vendor/other.cpp)
target_sources(TINY PUBLIC FILE_SET m TYPE CXX_MODULES BASE_DIRS src/modules FILES src/modules/tiny.cppm)
target_link_libraries(TINY PUBLIC libauxid)
set_target_properties(TINY PROPERTIES CXX_SCAN_FOR_MODULES ON)
"""
MODULE = """module;
#include <auxid/macros.hpp>
export module tiny;
import auxid;
export namespace tiny
{
  // Three times as much.
  auto thrice(au::i32 x) -> au::i64;

  class Counter
  {
  public:
    auto next() -> au::i32;

  private:
    au::i32 m_last{0};
  };
} // namespace tiny
"""
CODE = """module;
#include <auxid/macros.hpp>
module tiny;
namespace tiny
{
  auto thrice(au::i32 x) -> au::i64 { return static_cast<au::i64>(x) * 3; }
  auto Counter::next() -> au::i32 { return ++m_last; }
}
"""

def hash_of(d, commit, needed=(), before=""):
    """What packages/README.md says, as the lines and their SHA-256."""
    lines = b""
    for entry in subprocess.run(["git", "-C", str(d), "ls-tree", "-r", "-z", commit], capture_output=True, check=True).stdout.split(b"\0")[:-1]:
        about, path = entry.split(b"\t")
        mode, kind, name = about.decode().split()
        path = before.encode() + path
        if kind == "commit" and path.decode() in needed:
            lines += hash_of(needed[path.decode()], name, before=path.decode() + "/")[0]
            continue
        if kind == "blob":
            name = hashlib.sha256(subprocess.run(["git", "-C", str(d), "cat-file", "blob", name], capture_output=True, check=True).stdout).hexdigest()
        lines += f"{mode} {name} ".encode() + path + b"\n"
    return lines, hashlib.sha256(lines).hexdigest()


def hashes(d, *commits, needed=()):
    return "\n[sha256]\n" + "".join(f'"{c}" = "{hash_of(d, c, needed)[1]}"\n' for c in dict.fromkeys(commits))


with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    d = pathlib.Path(tmp).resolve()
    source = d / "tiny.git"
    (source / "src/modules").mkdir(parents=True)
    (source / "vendor").mkdir()
    (source / "CMakeLists.txt").write_text(CMAKE)
    (source / "src/modules/tiny.cppm").write_text(MODULE)
    (source / "tiny.cpp").write_text(CODE)
    (source / "vendor/other.cpp").write_text("int *other() { return new int; }\n")
    git(d, "init", "-q", source)
    commits = []
    for i in range(3):
        (source / "README.md").write_text(f"{i}\n")
        git(source, "add", "-A")
        git(source, "commit", "-qm", str(i))
        commits.append(git(source, "rev-parse", "HEAD"))
    offered = d / "offered"
    offered.mkdir()

    def offer(*versions, extra="", wrong=False):
        known = "".join(f'"{c}" = "{"0" * 64 if wrong or c not in commits else hash_of(source, c)[1]}"\n' for c in dict.fromkeys(c for _, c in versions))
        lines = "".join(f'"{name}" = "{commit}"\n' for name, commit in versions)
        (offered / "tiny.toml").write_text(
            f'[package]\nname = "tiny"\nabout = "Small numbers"\nurl = "{source.as_posix()}"\nlicense = "MIT"\n'
            f'target = "TINY"\nmodules = ["tiny"]\nexclude = ["vendor/"]\n{extra}\n[versions]\n{lines}\n[sha256]\n{known}')

    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]))

    def run(cwd, *args, code=0, packages=offered):
        done = subprocess.run([TOOL, *args], capture_output=True, text=True, cwd=cwd, env=os.environ | {"AUXID_PACKAGES": str(packages)})
        out = done.stdout + done.stderr
        expect(f"exit code of {args}", done.returncode == code, f"{done.returncode}\n{out}")
        return out

    # What there is.
    out = run(d, "packages")
    expect("list", out == "tiny 0.2.0  Small numbers. MIT\n", out)
    expect("search", "tiny" in run(d, "packages", "NUMB", "tin") and "no package" in run(d, "packages", "large", code=1))
    expect("none yet", "no packages yet" in run(d, "packages", code=1, packages=d))
    out = run(d, "help", "tiny")
    expect("help before it is there", "auxid add package tiny" in out and "Small numbers" in out, out)
    expect("no project", "needs a project" in run(d, "add", "package", "tiny", code=2))
    offer(("0.1.0", commits[0]), extra='nonsense = "x"\n')
    expect("a broken list", "tiny.toml:9: 'nonsense' is unknown" in run(d, "packages", code=2))
    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]), )

    # A real project.
    commit = git(ROOT / "libauxid", "rev-parse", "HEAD")
    run(d, "new", "executable", "User", "--yes", f"--auxid={ROOT / 'libauxid'}#{commit}")
    p = d / "User"
    expect("no such package", "there is no package 'huge'" in run(p, "add", "package", "huge", code=2))
    expect("no such version", "There is 0.2.0, 0.1.0" in run(p, "add", "package", "tiny@9", code=2))
    run(p, "add", "package", code=2)

    def state():
        return {f: (p / f).read_text() for f in ("CMakeLists.txt", "src/CMakeLists.txt", "auxid.toml", ".gitmodules")}

    before = state()
    root = before["CMakeLists.txt"]
    (p / "CMakeLists.txt").write_text(root.replace("auxid_setup_project()", "# nothing"))
    out = run(p, "add", "package", "tiny", code=2)
    expect("nowhere to put it", "cannot see where to add it in CMakeLists.txt" in out and not (p / "packages").exists(), out)
    (p / "CMakeLists.txt").write_text(root)
    offer(("0.2.0", "0" * 40))
    out = run(p, "add", "package", "tiny", code=2)
    expect("a commit that is gone", "Nothing was changed" in out and state() == before and not (p / "packages/tiny").exists(), out)
    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]))

    # What arrives is not what was validated.
    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]), wrong=True)
    out = run(p, "add", "package", "tiny", code=2)
    expect("another hash", "its SHA-256 differs" in out and state() == before and not (p / "packages/tiny").exists(), out)
    text = (offered / "tiny.toml").read_text()
    (offered / "tiny.toml").write_text(text.split("[sha256]")[0])
    expect("no hash", "has a version without its sha256" in run(p, "packages", code=2))
    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]))

    out = run(p / "src", "add", "package", "tiny@0.1.0", "--agent")
    expect("added", "made packages/tiny, version 0.1.0, MIT\n" in out and "changed auxid.toml\n" in out and "import tiny;" in out, out)
    toml = (p / "auxid.toml").read_text()
    expect("settings", 'believe = ["libauxid/", "packages/tiny/"]' in toml and '"packages/tiny/vendor/"]' in toml, toml)
    expect("the version is in git", commits[0] in git(p, "ls-files", "-s", "packages/tiny"))
    expect("there", "is there already" in run(p, "add", "package", "tiny@0.1.0") and "Here at 0.1.0" in run(p, "packages"))
    out = run(p, "help", "tiny")
    expect("help", "import tiny;" in out and "tiny: auto thrice(au::i32 x) -> au::i64\n" in out and "class Counter" in out
           and "next" not in out, out)
    out = run(p, "help", "tiny::thrice")
    expect("help about one", "Three times as much." in out and "packages/tiny/src/modules/tiny.cppm:8" in out, out)

    # It is used in Strict code.
    code = p / "src/cpp/User.cpp"
    text = code.read_text()
    code.write_text(text.replace("module User;\n", "module User;\n\nimport tiny;\n").replace("static_cast<i64>(value) * 2", "tiny::thrice(value) - value"))
    expect("the template is as expected", code.read_text().count("tiny") == 2, text)
    out = run(p, "test", "--agent")
    expect("tests", "tests: PASSED" in out, out)
    out = run(p, "validate")
    expect("validate", "0 errors" in out and "vendor" not in out, out)

    # Only what was validated is believed.
    tiny = p / "packages/tiny/tiny.cpp"
    tiny.write_text(CODE + "\n")
    expect("changed", "was changed after it was validated" in run(p, "validate", code=2))
    expect("changed, for a build", "was changed after it was validated" in run(p, "build", code=2))
    expect("changes are kept", "has changes of yours" in run(p, "add", "package", "tiny", code=2))
    tiny.write_text(CODE)
    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]), wrong=True)
    out = run(p, "add", "package", "tiny", code=2)
    expect("a newer one with another hash", "its SHA-256 differs" in out and git(p / "packages/tiny", "rev-parse", "HEAD") == commits[0], out)
    expect("another hash later", "its SHA-256 differs" in run(p, "build", code=2) and "its SHA-256 differs" in run(p, "validate", code=2))
    offer(("0.2.0", commits[1]), ("0.1.0", commits[0]))
    out = run(p, "add", "package", "tiny")
    expect("a newer one", "packages/tiny to 0.2.0" in out and commits[1] in git(p, "ls-files", "-s", "packages/tiny"), out)
    git(p / "packages/tiny", "checkout", "-q", commits[2])
    expect("not validated", "do not know as validated" in run(p, "validate", code=2) and "not validated" in run(p, "packages"))
    run(p, "add", "package", "tiny")
    git(p, "submodule", "deinit", "-f", "packages/tiny")
    expect("not fetched", "git submodule update --init packages/tiny" in run(p, "validate", code=2)
           and "git submodule update --init packages/tiny" in run(p, "add", "package", "tiny", code=2))

    # Two packages from one repository, which replace an older one.
    pair = d / "pair.git"
    git(d, "init", "-q", pair)
    (pair / "CMakeLists.txt").write_text("add_library(pair INTERFACE)\n")
    git(pair, "add", "-A")
    git(pair, "commit", "-qm", "old")
    old_pair = git(pair, "rev-parse", "HEAD")
    (pair / "CMakeLists.txt").write_text(
        "foreach(part one two)\n    if(part IN_LIST PAIR_PARTS)\n        add_subdirectory(${part})\n    endif()\nendforeach()\n")
    for part in ("one", "two"):
        (pair / part / "src").mkdir(parents=True)
        (pair / part / "CMakeLists.txt").write_text(
            f"add_library(pair-{part} STATIC)\ntarget_sources(pair-{part} PUBLIC FILE_SET CXX_MODULES FILES src/{part}.cppm)\n"
            f"target_link_libraries(pair-{part} PUBLIC libauxid)\n")
        (pair / part / "src" / f"{part}.cppm").write_text(
            f"export module pair.{part};\n\nimport auxid;\n\nexport namespace pair\n{{\n"
            f"  // It is {part}.\n  auto get_{part}() -> au::i32 {{ return {len(part)}; }}\n}}\n")
    git(pair, "add", "-A")
    git(pair, "commit", "-qm", "parts")
    new_pair = git(pair, "rev-parse", "HEAD")
    head = f'url = "{pair.as_posix()}"\nlicense = "MIT"\nexclude = []\n'
    for part, parts in (("one", '"one"'), ("two", '"one", "two"')):
        (offered / f"pair-{part}.toml").write_text(
            f'[package]\nname = "pair-{part}"\nabout = "Part {part}"\n{head}target = "pair-{part}"\nfolder = "pair"\ncode = "{part}/"\n'
            f'parts_variable = "PAIR_PARTS"\nparts = [{parts}]\nmodules = ["pair.{part}"]\n\n[versions]\n"2.0.0" = "{new_pair}"\n{hashes(pair, new_pair)}')
    (offered / "pair.toml").write_text(
        f'[package]\nname = "pair"\nabout = "Both"\n{head}target = "pair"\nmodules = ["pair"]\n'
        f'replaced_by = ["pair-one", "pair-two"]\n\n[versions]\n"1.0.0" = "{old_pair}"\n{hashes(pair, old_pair)}')
    run(d, "new", "executable", "Both", "--yes", f"--auxid={ROOT / 'libauxid'}#{commit}")
    q = d / "Both"
    out = run(q, "packages", "part")
    expect("the parts are listed", out == "pair-one 2.0.0  Part one. MIT\npair-two 2.0.0  Part two. MIT\n", out)
    expect("the old one is not", "pair 1.0.0" not in run(q, "packages"))
    out = run(q, "add", "package", "pair", code=2)
    expect("replaced", "was replaced by pair-one, pair-two" in out and "pair@1.0.0" in out, out)
    fresh = {f: (q / f).read_text() for f in ("CMakeLists.txt", "src/CMakeLists.txt", "auxid.toml")}
    run(q, "add", "package", "pair@1.0.0")
    expect("the old one is here", "Here at 1.0.0. Replaced by pair-one, pair-two" in run(q, "packages"))
    out = run(q, "add", "package", "pair-one", code=2)
    expect("the old one is in the way", "git rm -f packages/pair" in out, out)
    git(q, "rm", "-qf", "packages/pair")
    for f, text in fresh.items():
        (q / f).write_text(text)
    out = run(q, "add", "package", "pair-one")
    expect("a part", "made packages/pair, version 2.0.0" in out and "import pair.one;" in out, out)
    cmake = (q / "CMakeLists.txt").read_text()
    expect("only one part", "set(PAIR_PARTS\n    one\n)\n" in cmake, cmake)
    out = run(q, "add", "package", "pair-two", "--agent")
    expect("another part", "made" not in out and "changed CMakeLists.txt\n" in out and "auxid.toml" not in out, out)
    cmake = (q / "CMakeLists.txt").read_text()
    expect("both parts", "set(PAIR_PARTS\n    one\n    two\n)\n" in cmake and cmake.count("add_subdirectory(packages/pair)") == 1, cmake)
    expect("both are there", "is there already" in run(q, "add", "package", "pair-one") and run(q, "packages").count("Here at 2.0.0") == 2)
    out = run(q, "help", "pair-two")
    expect("help about a part", "get_two" in out and "get_one" not in out, out)
    code = q / "src/cpp/Both.cpp"
    text = code.read_text()
    code.write_text(text.replace("module Both;\n", "module Both;\n\nimport pair.one;\nimport pair.two;\n").replace(
        "static_cast<i64>(value) * 2", "static_cast<i64>(value) * 2 + pair::get_one() - pair::get_two()"))
    out = run(q, "test", "--agent")
    expect("parts work", "tests: PASSED" in out, out)
    out = run(q, "validate")
    expect("parts are believed", "0 errors" in out, out)

    # A package that needs another one, and has other people's code as a submodule.
    other = d / "other.git"
    git(d, "init", "-q", other)
    (other / "other.h").write_text("#define OTHER 5\n")
    git(other, "add", "-A")
    git(other, "commit", "-qm", "other")
    big = d / "big.git"
    (big / "src").mkdir(parents=True)
    git(d, "init", "-q", big)
    for name, url in (("vendor/other", other), ("unused", other)):
        git(big, "-c", "protocol.file.allow=always", "submodule", "--quiet", "add", url.as_posix(), name)
    (big / "CMakeLists.txt").write_text(
        "if(NOT TARGET TINY)\n    message(FATAL_ERROR \"tiny has to be first\")\nendif()\nadd_library(big STATIC)\n"
        "target_sources(big PUBLIC FILE_SET CXX_MODULES FILES src/big.cppm)\n"
        "target_include_directories(big SYSTEM PRIVATE vendor/other)\ntarget_link_libraries(big PUBLIC libauxid TINY)\n")
    (big / "src/big.cppm").write_text(
        "module;\n#include <other.h>\nexport module big;\n\nimport auxid;\nimport tiny;\n\nexport namespace big\n{\n"
        "  // Fifteen.\n  auto get() -> au::i64 { return tiny::thrice(OTHER); }\n}\n")
    git(big, "add", "-A")
    git(big, "commit", "-qm", "big")
    new_big = git(big, "rev-parse", "HEAD")
    (offered / "big.toml").write_text(
        f'[package]\nname = "big"\nabout = "Needs tiny"\nurl = "{big.as_posix()}"\nlicense = "MIT"\ntarget = "big"\n'
        f'needs = ["tiny"]\nsubmodules = ["vendor/other"]\nmodules = ["big"]\nexclude = ["vendor/"]\n\n[versions]\n'
        f'"0.2.0" = "{new_big}"\n{hashes(big, new_big, needed={"vendor/other": other})}')
    run(d, "new", "executable", "Needs", "--yes", f"--auxid={ROOT / 'libauxid'}#{commit}")
    n = d / "Needs"
    out = run(n, "add", "package", "big")
    expect("what it needs", "made packages/tiny, version 0.2.0" in out and "made packages/big, version 0.2.0" in out, out)
    cmake = (n / "CMakeLists.txt").read_text()
    expect("what it needs is first", 0 < cmake.find("add_subdirectory(packages/tiny)") < cmake.find("add_subdirectory(packages/big)"), cmake)
    expect("only the submodules that it needs", (n / "packages/big/vendor/other/other.h").exists() and not list((n / "packages/big/unused").glob("*")))
    expect("both are there", run(n, "add", "package", "big").count("is there already") == 2)
    code = n / "src/cpp/Needs.cpp"
    text = code.read_text()
    code.write_text(text.replace("module Needs;\n", "module Needs;\n\nimport big;\n").replace(
        "static_cast<i64>(value) * 2", "static_cast<i64>(value) * 2 + big::get() - 15"))
    out = run(n, "test", "--agent")
    expect("it works", "tests: PASSED" in out, out)
    out = run(n, "validate")
    expect("it is believed", "0 errors" in out, out)
    header = n / "packages/big/vendor/other/other.h"
    header.write_text("#define OTHER 6\n")
    expect("a changed submodule", "packages/big was changed" in run(n, "build", code=2))
    git(n / "packages/big/vendor/other", "commit", "-qam", "six")
    expect("another commit of a submodule", "packages/big was changed" in run(n, "build", code=2))


    run(d, "new", "legacy_static_lib", "Old", "--yes", f"--auxid={ROOT / 'libauxid'}#{commit}")
    expect("no modules", "does not use modules" in run(d / "Old", "add", "package", "tiny", code=2))

print(f"{len(failures)} problems")
print("\n".join(failures))
sys.exit(bool(failures))
