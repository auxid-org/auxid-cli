#!/usr/bin/env python3
"""Checks what auxid-migrate says about a small project, and that its baseline only lets old problems through.

usage: migrate.py <auxid-validator>
"""
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from common import HARDENED, ROOT, SDK

VALIDATOR = pathlib.Path(sys.argv[1]).resolve()
TOOL = VALIDATOR.with_name("auxid-migrate" + VALIDATOR.suffix)
failures = []


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}\n{detail}")


# A codebase with a style of its own, and nothing from Auxid in it.
BASE_H = """#pragma once
#include <memory>
int twice(int x);
int read_it(const std::unique_ptr<int> &p);
"""
BASE_CC = """#include "base.h"
int twice(int x) { return x < 1000 ? x : 0; }
int read_it(const std::unique_ptr<int> &p) { return *p; }
"""
TEXT_H = """#pragma once
#include <string>
const std::string &pick(const std::string &a, const std::string &b);
"""
TEXT_CC = """#include "text.h"
#include "base.h"
#include <vector>
const std::string &pick(const std::string &a, const std::string &b)
{
    std::vector<int> v{1};
    const int &r = v[0];
    v.clear();
    return r == 1 ? a : b;
}
int Use_Both() { return twice(3); }
"""
MAIN = """#include "text.h"
#include "base.h"
#include <vendor.h>
int main()
{
    const std::string a = "a", b = "b";
    vendor::log(1);
    return int(pick(a, b).size()) + twice(2);
}
"""

with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as d:
    d = pathlib.Path(d).resolve()
    (d / "vendor").mkdir()
    (d / "vendor/vendor.h").write_text("#pragma once\nnamespace vendor { void log(int x); }\n")
    (d / "build").mkdir()

    def write(files):
        for name, text in files.items():
            (d / name).parent.mkdir(exist_ok=True)
            (d / name).write_text(text)
        flags = ["-std=c++20", "-fno-exceptions", "-fno-rtti", "-Isrc", "-isystem", "vendor", *HARDENED, *SDK]
        (d / "build/compile_commands.json").write_text(json.dumps(
            [{"directory": str(d), "file": str(f), "arguments": ["clang++", *flags, "-c", str(f)]}
             for f in sorted([*d.rglob("src/*.cc"), *d.rglob("extra/*.cc")])]))

    def run(*args):
        done = subprocess.run([TOOL, *args], capture_output=True, text=True, cwd=d)
        return done.returncode, done.stdout + done.stderr

    START = {"src/base.h": BASE_H, "src/base.cc": BASE_CC, "src/text.h": TEXT_H, "src/text.cc": TEXT_CC,
             "src/main.cc": MAIN}

    # ---- The report
    write(START)
    before = {f: f.read_bytes() for f in d.rglob("src/*")}
    code, out = run("report")
    expect("report", code == 0 and out.startswith("5 files, 5 functions. 2 (40%) would pass"), out)
    expect("says what it could not see", "1 function cannot be looked into" in out, out)
    expect("nothing about style", not any(w in out for w in ("trailing", "not-compliant", "explicit")), out)
    expect("the same every time", all(run("report", f"-j={j}")[1] == out for j in (1, 3)))
    code, out = run("report", "--json")
    r = json.loads(out)
    expect("whose move it is", r["blocked_by"]["code"]["functions"] == 3 and r["blocked_by"]["libraries"]["functions"] == 1
           and r["blocked_by"]["validator"]["functions"] == 0, out)
    tasks = {t["task"]: t for t in r["tasks"]}
    expect("a call and what it calls are one task", tasks.get("write the lifetimes of pick", {}).get("functions") == 2, out)
    expect("a wrapper for a library", tasks.get("wrap what is used of vendor", {}).get("names") == 1, out)
    order = [(o["files"], o["step"], o["used_by"]) for o in r["order"]]
    expect("what others use comes first, and pairs stay together", order == [
        (["src/base.cc", "src/base.h"], 1, 2), (["src/text.cc", "src/text.h"], 2, 1), (["src/main.cc"], 3, 0)], out)
    expect("what is wrong in the code", set(r["rules_in_code"]) == {"maybe-empty", "missing-lifetime"}, out)
    expect("not ready", not any(o["ready"] for o in r["order"]), out)
    code, out = run("report", "--agent")
    lines = [x for x in out.splitlines() if not x.startswith("build: ")]
    expect("agent: the state", code == 0 and lines[0].startswith("migrate: 2 of 5 functions in 5 files would pass as Strict (40%)"), out)
    expect("agent: the next files, and each place", lines[1].startswith("next: src/base.cc + src/base.h, 1 of 2 functions pass")
           and lines[2].startswith("src/base.cc:3:") and " maybe-empty: " in lines[2]
           and lines[3] == "then: src/text.cc + src/text.h, src/main.cc" and "maybe-empty (1): " in out, out)
    write({"src/base.cc": BASE_CC.replace("return *p;", "return p ? *p : 0;")})
    code, out = run("report", "--agent")
    expect("agent: then the next", "adds it: src/base.cc + src/base.h\n" in out and "\nnext: src/text.cc + src/text.h" in out
           and "maybe-empty" not in out, out)
    ready = [o["files"] for o in json.loads(run("report", "--json")[1])["order"] if o["ready"]]
    expect("ready", ready == [["src/base.cc", "src/base.h"]], str(ready))
    write(START)
    code, out = run("report", "--json", "src/base.h", "src/base.cc")
    expect("only some files", json.loads(out)["functions"] == 2 and len(json.loads(out)["order"]) == 1, out)
    expect("exclude", "text" not in run("report", "--exclude=src/text.cc", "--exclude=src/text.h")[1])
    expect("changes nothing", before == {f: f.read_bytes() for f in d.rglob("src/*")})

    write({"src/base.h": BASE_H.replace("#pragma once\n", "#pragma once\n#include <auxid/validator.hpp>\n")})
    code, out = run("report")
    expect("a file that cannot be read", code == 2, out)
    write(START)

    # ---- The baseline
    file = d / "auxid-baseline.json"
    expect("no baseline yet", run("check")[0] == 2)
    code, out = run("baseline")
    first = file.read_text()
    expect("write it", code == 0 and str(d) not in first, out + first)
    code, out = run("check")
    expect("nothing new", code == 0 and out == "PASSED: 0 new problems, 0 fixed, in 3 compiled files\n", out)

    def changed(name, files, code, *wanted, unwanted=()):
        write(files)
        got, out = run("check")
        expect(name, got == code and all(w in out for w in wanted) and not any(u in out for u in unwanted), out)
        return out

    changed("moved lines", {"src/base.cc": "\n\n// Words.\n" + BASE_CC}, 0, "PASSED: 0 new problems, 0 fixed")
    changed("a new problem of a new kind", {"src/base.cc": BASE_CC + "int bad(int *p) { return *p; }\n"}, 1,
            "src/base.cc:4:", "[raw-pointer]", "FAILED: 1 new problem", unwanted=["maybe-empty"])
    changed("one more of an old kind",
            {"src/base.cc": BASE_CC + "int more(const std::unique_ptr<int> &p) { return *p; }\n"}, 1,
            "src/base.cc:3:", "src/base.cc:4:", "note: 1 of these 2 is new", "FAILED: 1 new problem")
    code, out = run("check", "--agent")
    expect("agent: new problems", code == 1 and re.search(r"^src/base.cc:3:\d+,4:\d+ maybe-empty: ", out, re.M)
           and "maybe-empty (1): " in out, out)
    code, out = run("baseline")
    expect("a baseline does not grow by itself", code == 1 and "was not changed" in out and file.read_text() == first, out)
    changed("a new file", {"src/base.cc": BASE_CC, "extra/new.cc": "int n(int *p) { return *p; }\n"}, 1,
            "extra/new.cc:1:", "FAILED: 1 new problem")
    code, out = run("baseline", "--accept-new")
    expect("unless it is told to", code == 0 and "extra/new.cc" in file.read_text() and run("check")[0] == 0, out)
    (d / "extra/new.cc").rename(d / "extra/other.cc")
    changed("a renamed file", {}, 0, "PASSED: 0 new problems, 0 fixed")
    (d / "extra/other.cc").unlink()
    changed("a deleted file", {}, 0, "PASSED: 0 new problems, 1 fixed", "keep it that way")
    code, out = run("baseline")
    expect("back to the start", code == 0 and file.read_text() == first, out)

    changed("a fix", {"src/base.cc": BASE_CC.replace("return *p;", "return p ? *p : 0;")}, 0, "PASSED: 0 new problems, 1 fixed")
    expect("lock it in", run("baseline")[0] == 0)
    changed("and it cannot come back", {"src/base.cc": BASE_CC}, 1, "[maybe-empty]", "FAILED: 1 new problem")
    write(START)
    run("baseline", "--accept-new")

    # Writing the lifetimes shows what was wrong inside all the time. That must not punish whoever wrote them.
    mark = lambda t: t.replace("const std::string &pick(const std::string &a, const std::string &b)",
                               "const std::string &AU_IN(x) pick(const std::string &AU_IN(x) a, const std::string &AU_IN(x) b)")
    header = ROOT / "include/auxid/validator.hpp"
    marked = {"src/text.h": mark(TEXT_H).replace("#include <string>", f'#include "{header}"\n#include <string>'),
              "src/text.cc": mark(TEXT_CC)}
    out = changed("lifetimes were written", marked, 0, "PASSED: 0 new problems", "1 problem can only be seen now")
    expect("and the baseline takes that", run("baseline")[0] == 0 and "invalidated-borrow" in file.read_text(), out)
    write({"src/text.h": TEXT_H, "src/text.cc": TEXT_CC})
    run("baseline", "--accept-new")

    changed("cannot be read any more", {"src/main.cc": MAIN + "broken(\n"}, 2, "INCOMPLETE", "cannot be read any more")
    write(START)
    code, out = run("baseline", "--accept-new", "src/base.cc", "src/base.h")
    changed("the baseline knows what it is about", {"src/text.cc": TEXT_CC + "int bad(int *p) { return *p; }\n"}, 0, "PASSED")

    # A check that read nothing of what it was asked for must not pass.
    write(START)
    (d / "src/old.c").write_text("int old(int *p) { return *p; }\n")
    for command in ("baseline", "check", "report"):
        for name, why in (("src/bsae.cc", "does not exist"), ("src/old.c", "is a C file"), ("vendor", "was not read")):
            code, out = run(command, "--accept-new", "src/base.cc", name)
            expect(f"{command} of {name}", code == 2 and why in out and "PASSED" not in out and "wrote" not in out, out)
    code, out = run("baseline", "--accept-new", "src/base.cc", "src/base.h", "src/text.cc")
    (d / "src/text.cc").unlink()
    (d / "src/main.cc").write_text("int main() {}\n")
    commands = json.loads((d / "build/compile_commands.json").read_text())
    (d / "build/compile_commands.json").write_text(json.dumps([c for c in commands if c["file"] != str(d / "src/text.cc")]))
    code, out = run("check")
    expect("a file of the baseline may be deleted", code == 0 and "PASSED" in out, out)
    write(START)
    run("baseline", "--accept-new")
    text = json.loads(file.read_text())
    text["auxid"] = "0.1.0"
    file.write_text(json.dumps(text))
    code, out = run("check")
    expect("a baseline of another version", code == 0 and "is from auxid 0.1.0" in out, out)
    run("baseline")

    # The same with a build that only has the files of Ninja, and with C in it.
    if shutil.which("ninja"):
        (d / "build/compile_commands.json").unlink()
        flags = " ".join(["-std=c++20", "-fno-exceptions", "-fno-rtti", "-I../src", "-isystem ../vendor", *HARDENED, *SDK])
        (d / "build/build.ninja").write_text(
            f"rule cxx\n  command = clang++ {flags} -c $in -o $out\nrule cc\n  command = clang -c $in -o $out\n"
            "build base.o: cxx ../src/base.cc\nbuild old.o: cc ../src/old.c\n")
        file.unlink()
        code, out = run("baseline")
        expect("C files are named", code == 0 and "in 1 compiled file (1 C file left out)" in out, out)
        code, out = run("check", "src/old.c")
        expect("only a C file", code == 2 and "is a C file" in out, out)

print(f"{len(failures)} problems")
print("\n".join(failures))
sys.exit(bool(failures))
