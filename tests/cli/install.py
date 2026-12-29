#!/usr/bin/env python3
"""Installs the tools, and checks that they work from there and never look into the source tree.

usage: install.py <auxid-validator>
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from common import CHECKED, EXE, HARDENED, ROOT

VALIDATOR = pathlib.Path(sys.argv[1]).resolve()
FLAGS = ["-std=c++20", "-fno-exceptions", *HARDENED, *CHECKED]
bad = 0


def expect(name, ok, out=""):
    global bad
    bad += not ok
    print(("ok: " if ok else "FAIL: ") + name + ("" if ok else f"\n{out}"))


def run(cwd, *args):
    done = subprocess.run([str(a) for a in args], cwd=cwd, capture_output=True, text=True)
    return done.returncode, done.stdout + done.stderr


with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    here = pathlib.Path(tmp).resolve()
    if len(sys.argv) > 2:  # One that is installed already.
        prefix = pathlib.Path(sys.argv[2]).resolve()
    else:
        prefix = here / "with space"
        build = next(p for p in VALIDATOR.parents if (p / "CMakeCache.txt").exists())
        code, out = run(here, "cmake", "--install", build, "--component", "auxid", "--config", VALIDATOR.parent.name, "--prefix", prefix)
        expect("install", code == 0, out)
    auxid, validator = prefix / f"bin/auxid{EXE}", prefix / f"bin/auxid-validator{EXE}"
    names = sorted(p.name for p in prefix.iterdir())
    expect("only what belongs to auxid", names == ["bin", "include", "share"] and len(list((prefix / "bin").iterdir())) == 3, names)

    headers = prefix / "share/auxid/clang/include"
    missing = [n for n in ("immintrin.h", "arm_neon.h", "arm_vector_types.h", "arm_sve.h") if not (headers / n).is_file()]
    expect("headers of Clang for x86-64 and ARM64", not missing, missing)

    # A path of the source tree in the output would mean that it was used.
    code, out = run(here, auxid, "doctor")
    others = out.replace(str(prefix), "")  # The package itself may be in the source tree.
    expect("doctor", others != out and str(ROOT) not in others and str(VALIDATOR.parent) not in others, out)
    code, out = run(here, auxid, "--version")
    expect("version", code == 0 and out.startswith("auxid "), out)

    (here / "a.cpp").write_text("#include <auxid/validator.hpp>\n#include <cstddef>\n#include <string>\nAU_PROFILE(strict);\n"
                                "auto f() -> std::size_t\n{\n  const std::string *p = nullptr;\n  {\n    const std::string s;\n    p = &s;\n  }\n"
                                "  return p->size();\n}\n")
    code, out = run(here, validator, "check", "a.cpp", "--", *FLAGS, f"-I{prefix}/include")
    expect("check", code == 1 and "a.cpp:12:" in out and "could not be parsed" not in out, out)

    for f in (ROOT / "examples/isqrt").iterdir():
        shutil.copy(f, here / f.name)
    code, out = run(here, validator, "prove", "isqrt.cpp", "--", *FLAGS, f"-I{prefix}/include")
    expect("prove", code == 0, out)

    code, out = run(here, auxid, "help", "String::try_reserve")
    expect("help", code == 0 and "try_reserve(usize new_cap)" in out and str(ROOT) not in out.replace(str(prefix), ""), out)
    if os.name != "nt":
        pages = sorted(p.name for p in (prefix / "share/man/man1").iterdir())
        page = (prefix / "share/man/man1/auxid.1").read_text()
        expect("pages for man", pages == ["auxid-migrate.1", "auxid-validator.1", "auxid.1"] and ".SH NAME\nauxid \\- " in page
               and "```" not in page and "](" not in page, pages)

    marked = prefix / "share/auxid/templates/common/README.md"
    if len(sys.argv) < 3:
        marked.write_text(marked.read_text() + "\nfrom the installed one\n")
    code, out = run(here, auxid, "new", "executable", "Hello", "--no-git")
    expect("new", code == 0 and (here / "Hello/AGENTS.md").exists() and
           (len(sys.argv) > 2 or "from the installed one" in (here / "Hello/README.md").read_text()), out)

    if os.name != "nt":  # Through a link, as package managers do it.
        (here / "bin").mkdir()
        (here / "bin/auxid").symlink_to(auxid)
        code, out = run(here, here / "bin/auxid", "explain", "bounds")
        expect("through a link", code == 0 and out.startswith("bounds\n"), out)
sys.exit(bad != 0)
