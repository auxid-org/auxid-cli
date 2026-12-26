#!/usr/bin/env python3
"""Checks that functions with conditions are tried with inputs that the validator makes up, and that nothing really runs."""
import json
import re
import subprocess
import sys
import tempfile
import pathlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from common import CHECKED, HARDENED, INCLUDE, ROOT, SDK

TOOL = sys.argv[1]
HERE = ROOT / "tests/validator/inputs"
FLAGS = ["-std=c++20", "-fno-exceptions", INCLUDE, *HARDENED, *CHECKED, *SDK]
bad = []


def expect(name, ok, detail=""):
    print(f"{'ok  ' if ok else 'FAIL'} {name}")
    if not ok:
        bad.append(f"{name}: {detail}")


def check(file, *options):
    done = subprocess.run([TOOL, "check", "--compliance=off", *options, file, "--", *FLAGS], capture_output=True, text=True)
    return done.returncode, done.stdout + done.stderr


for file in ("bad.cpp", "bad_members.cpp", "bad_lists.cpp", "good.cpp"):
    wanted = {n: line.split("// wrong: ")[1] for n, line in enumerate((HERE / file).read_text().splitlines(), 1)
              if "// wrong: " in line and not line.startswith("//")}
    code, out = check(HERE / file, "--inputs=200", "--json")
    found = {d["line"]: d for d in json.loads(out)["diagnostics"] if d["rule"] not in ("weak-goal", "missing-goal")}
    expect(f"{file}: the marked lines, and no other", found.keys() == wanted.keys(), f"{sorted(wanted)}\n{out}")
    for line, text in wanted.items():
        got = found.get(line, {"text": "", "rule": ""})
        expect(f"{file}:{line}", text in got["text"] and got["rule"] == "runtime", f"no '{text}' in: {got['text']}")
    expect(f"{file}: exit code", code == bool(wanted), code)

# Whether anything says what a function should do.
goals = [(n, *line.split("// goal: ")[1].split(" ", 1)) for n, line in enumerate((HERE / "goals.cpp").read_text().splitlines(), 1)
         if "// goal: " in line]
code, out = check(HERE / "goals.cpp", "--inputs=200", "--json")
found = {(d["line"], f"[{d['rule']}]"): d for d in json.loads(out)["diagnostics"]}
expect("goals.cpp: the marked lines, and no other", found.keys() == {(n, rule) for n, rule, _ in goals}, f"{sorted(found)}\n{out}")
for line, rule, text in goals:
    got = found.get((line, rule), {"text": "", "severity": ""})
    expect(f"goals.cpp:{line}", text in got["text"] and got["severity"] == ("error" if rule == "[runtime]" else "warning"), f"no '{text}' in: {got}")
code, out = check(HERE / "goals.cpp", "--inputs=200", "--goals=off")
expect("--goals=off", "missing-goal" not in out and "weak-goal" in out and "11 examples" in out, out[-600:])
code, out = check(HERE / "goals.cpp", "--inputs=200", "--goals=no")
expect("--goals=no", code == 2 and "--goals is on or off" in out, out)
code, out = check(HERE / "goals.cpp", "--inputs=200")
expect("counts the examples", "11 examples" in out, out[-600:])
code, out = check(HERE / "goals.cpp")
expect("goals are not looked at without --inputs", code == 0 and "goal]" not in out, out)

_, out = check(HERE / "good.cpp", "--inputs=200")
expect("counts what it did", re.search(r"10 functions with conditions tried, [0-9]{4} calls\. Not tried: ", out), out)
for name, why in {"stop": "Clang cannot evaluate 'exit'", "counted": "it uses a global variable",
                  "forever": "it takes too long", "never": "no value was found", "one": "no object can be made"}.items():
    expect(f"says why it did not try {name}", re.search(rf"{name} \([^)]*{why}", out), out)
expect("the same every time", check(HERE / "bad.cpp", "--inputs=50") == check(HERE / "bad.cpp", "--inputs=50"))

code, out = check(HERE / "bad.cpp")
expect("not asked for", code == 0 and "generated inputs" not in out, out)
code, out = check(HERE / "bad.cpp", "--inputs=1")
expect("only as many as asked for", "12 functions with conditions tried, 12 calls" in out, out)

# What comes after must see the code as it was.
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    twice = pathlib.Path(tmp) / "a.cpp"
    twice.write_text("""#include <auxid/validator.hpp>
AU_PROFILE(strict);
auto inner(int x) -> int { AU_REQUIRES(x > 0); return x; }
auto outer(int x) -> int { AU_REQUIRES(x > 0); AU_ENSURES(r, r == x); return inner(x); }
auto last(int x) -> int { AU_REQUIRES(x > -5); return inner(x); }
""")
    code, out = check(twice, "--inputs=100")
    expect("functions that call each other", out.count("error: ") == 1 and "AU_REQUIRES failed: x > 0, in last(0)" in out, out)

print("\n".join(bad))
sys.exit(bool(bad))
