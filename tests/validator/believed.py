#!/usr/bin/env python3
"""Checks that a library that is believed has to be built with the same checks as the code that uses it.

usage: believed.py <auxid-validator>
"""
import json
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from common import CHECKED, CLANG, HARDENED, INCLUDE, SDK

TOOL = sys.argv[1]
BASE = [str(CLANG), *SDK, "-std=c++20", "-fno-exceptions", INCLUDE, "-D__auxid_validator__"]
HEAD = "#include <auxid/validator.hpp>\n#include <vector>\n"
FILES = {
    "lib/pkg.cppm": "module;\n" + HEAD + "export module pkg;\nAU_PROFILE(strict);\n"
                    "export inline auto at(const std::vector<int> &v, unsigned long i) -> int { return v[i]; }\n",
    "lib/more.cpp": HEAD + "AU_PROFILE(strict);\nauto more(const std::vector<int> &v) -> int { return v[0]; }\n",
    "lib/old.c": "int old(void) { return 1; }\n",
    "main.cpp": HEAD + "import pkg;\nAU_PROFILE(strict);\nauto f(const std::vector<int> &v) -> int { return at(v, 10); }\n",
}
ALL = [*HARDENED, *CHECKED]
bad = 0


def check(name, library, wanted, options=("--believe=lib/",), project=ALL, module=None, code=None):
    """`wanted` has the rules that are reported, and how many files each of them is about."""
    global bad
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        here = pathlib.Path(tmp).resolve()
        (here / "lib").mkdir()
        commands = []
        for file, text in FILES.items():
            (here / file).write_text(text)
            flags = project if file == "main.cpp" else library if file != "lib/pkg.cppm" or module is None else module
            extra = ["-x", "c++-module", "-fmodule-output=pkg.pcm"] if file.endswith(".cppm") else \
                ["-fmodule-file=pkg=pkg.pcm"] if file == "main.cpp" else []
            commands.append({"directory": str(here), "file": str(here / file),
                             "arguments": [*BASE, *flags, *extra, "-o", f"{file}.o", "-c", str(here / file)]})
        subprocess.run(commands[0]["arguments"], cwd=here, check=True)
        (here / "compile_commands.json").write_text(json.dumps(commands))
        done = subprocess.run([TOOL, "check", "--compliance=off", "--json", "-p", ".", *options, "main.cpp"],
                              cwd=here, capture_output=True, text=True)
        try:
            found = [d for d in json.loads(done.stdout)["diagnostics"] if d["rule"] in ("unhardened", "unchecked-arithmetic", "finite-loops", "stack-probes")]
        except ValueError:
            found = [{"rule": "no output", "message": done.stdout + done.stderr}]
        got = {}
        for d in found:
            text = d.get("text", d.get("message", ""))
            files = 1 + int(text.split("(and ")[1].split()[0]) if "(and " in text else 1
            got.setdefault(d["rule"], []).append(files)
        ok = got == wanted and done.returncode == (code or (1 if wanted else 0))
        bad += not ok
        print(("ok: " if ok else "FAIL: ") + name + ("" if ok else f"\nexit {done.returncode}, {found}\n{done.stderr}"))


check("the same flags", ALL, {})
check("without the checks of the library", CHECKED, {"unhardened": [2]})
check("only the module is without them", ALL, {"unhardened": [1]}, module=CHECKED)
check("without checked arithmetic", [*HARDENED, *CHECKED[2:]], {"unchecked-arithmetic": [2] * 5})
check("may remove endless loops", [*ALL, "-ffinite-loops"], {"finite-loops": [2]})
if sys.platform == "linux":
    check("may skip the guard page", [*ALL, "-fno-stack-clash-protection"], {"stack-probes": [2]})
if sys.platform == "darwin":
    check("no limit for frames", [*ALL, "-Wno-frame-larger-than"], {"stack-probes": [2]})
    check("a large frame is only a warning", [*ALL, "-Wno-error=frame-larger-than"], {"stack-probes": [2]})
check("the last flag counts", [*ALL, "-fno-sanitize=shift-exponent"], {"unchecked-arithmetic": [2]})
check("undefined has most of them", [*HARDENED, "-fsanitize=undefined", "-fsanitize=float-cast-overflow", *CHECKED[2:]], {})
check("wrapping is defined too", [*HARDENED, "-fwrapv", *CHECKED, "-fno-sanitize=signed-integer-overflow", "-fwrapv"], {}, module=ALL)
check("more than the project is fine", ALL, {}, project=[*HARDENED, *CHECKED[3:]])
# Strict code cannot call it then, which is another report.
check("one that is excluded is not believed", [], {}, ("--exclude=lib/pkg.cppm", "--exclude=lib/more.cpp", "--believe=lib/"), code=1)


# A class of the library that borrows, but does not say so.
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    here = pathlib.Path(tmp).resolve()
    (here / "lib").mkdir()
    (here / "lib/text.hpp").write_text("""#pragma once
#include <auxid/validator.hpp>
#include <string>
struct Silent { const char *p = nullptr; };
struct Inside { int n = 0; Silent silent; };
struct AU_LIFETIME(a) Says { const char *AU_IN(a) p = nullptr; };
struct Handle { void *AU_IN(static) p = nullptr; };
struct AU_TRUSTED("owns it, and never frees it") Leaks { char *p = nullptr; };
struct Owns { char *p = nullptr; Owns() = default; Owns(const Owns &) = delete; ~Owns() { delete p; } };
""")
    (here / "main.cpp").write_text("""#include "lib/text.hpp"
AU_PROFILE(strict);
auto a(const Silent &) -> void {}
auto b(const Inside &) -> void {}
auto c(const Says &) -> void {}
auto d(const Handle &) -> void {}
auto e(const Leaks &) -> void {}
auto f(const Owns &) -> void {}
""")
    done = subprocess.run([TOOL, "check", "--compliance=off", "--json", "--believe=lib/", "main.cpp", "--", *BASE[1:], *ALL],
                          cwd=here, capture_output=True, text=True)
    lines = [(d["line"], d["rule"]) for d in json.loads(done.stdout)["diagnostics"] if d["severity"] == "error"] if done.stdout else done.stderr
    ok = lines == [(3, "hidden-borrow"), (4, "hidden-borrow")]
    bad += not ok
    print(("ok: " if ok else "FAIL: ") + "a hidden borrow" + ("" if ok else f"\n{lines}\n{done.stdout}"))

# Numbers of another library are known as such when they come through a module too.
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    here = pathlib.Path(tmp).resolve()
    (here / "far").mkdir()
    (here / "far/vec.hpp").write_text("#pragma once\nnamespace far { struct Vec { float x, y; }; struct Text { const char *p; }; }\n")
    (here / "shapes.cppm").write_text('module;\n#include "far/vec.hpp"\n' + HEAD + "export module shapes;\nAU_PROFILE(strict);\n"
                                      "export struct Point { far::Vec at; };\nexport using Name = far::Text;\n")
    (here / "main.cpp").write_text(HEAD + "import shapes;\nAU_PROFILE(strict);\n"
                                   "auto x_of(const Point &p) -> float { return p.at.x; }\nauto f(const Name &) -> void {}\n")
    commands = [{"directory": str(here), "file": str(here / file),
                 "arguments": [*BASE, *ALL, "-I.", *extra, "-o", f"{file}.o", "-c", str(here / file)]}
                for file, extra in (("shapes.cppm", ["-x", "c++-module", "-fmodule-output=shapes.pcm"]),
                                    ("main.cpp", ["-fmodule-file=shapes=shapes.pcm"]))]
    subprocess.run(commands[0]["arguments"], cwd=here, check=True)
    (here / "compile_commands.json").write_text(json.dumps(commands))
    done = subprocess.run([TOOL, "check", "--compliance=off", "--json", "-p", ".", "--exclude=far/", "shapes.cppm", "main.cpp"],
                          cwd=here, capture_output=True, text=True)
    lines = [(d["line"], d["rule"]) for d in json.loads(done.stdout)["diagnostics"] if d["severity"] == "error"] if done.stdout else done.stderr
    ok = lines == [(6, "unknown-library")]
    bad += not ok
    print(("ok: " if ok else "FAIL: ") + "numbers through a module" + ("" if ok else f"\n{lines}\n{done.stdout}"))
# Notes say what to do about a header that Strict cannot rely on, once per header.
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    here = pathlib.Path(tmp).resolve()
    (here / "far").mkdir()
    (here / "far/box.hpp").write_text("#pragma once\nnamespace far { struct Box { int *p; }; }\n")
    (here / "near.hpp").write_text("#pragma once\nauto near_by(int a) -> int;\n")
    (here / "main.cpp").write_text('#include "near.hpp"\n#include <box.hpp>\n' + HEAD + "AU_PROFILE(strict);\n"
                                   "auto a(int x) -> int { return near_by(x); }\nauto b(int x) -> int { return near_by(x); }\n"
                                   "auto c(const far::Box &) -> void {}\nauto d(const far::Box &) -> void {}\n")
    for how, exclude, notes in (("-isystem", [], ["AU_PROFILE(strict) in it is enough", "with -I and not with -isystem"]),
                                ("-I", [], ["AU_PROFILE(strict) in it is enough"] * 2),
                                ("-isystem", ["--exclude=far/"], ["AU_PROFILE(strict) in it is enough"]),
                                ("-isystem", [f"--exclude={here}/far"], ["AU_PROFILE(strict) in it is enough"])):
        done = subprocess.run([TOOL, "check", "--compliance=off", *exclude, "main.cpp", "--", *BASE[1:], *ALL, how, "far"],
                              cwd=here, capture_output=True, text=True)
        out = done.stdout + done.stderr
        said = [line for line in out.splitlines() if "note: this file" in line]
        ok = done.returncode == 1 and len(said) == len(notes) and all(any(n in line for line in said) for n in notes)
        bad += not ok
        print(("ok: " if ok else "FAIL: ") + " ".join(["what to do about a header,", how, *exclude]).replace(str(here), "…") + ("" if ok else f"\n{out}"))
sys.exit(bad != 0)
