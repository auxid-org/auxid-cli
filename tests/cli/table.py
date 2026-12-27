#!/usr/bin/env python3
"""Checks the hosted table of versions: who can sign it, what is refused, and `auxid update`. Nothing uses the network.

usage: table.py <auxid-validator>
"""
import functools
import hashlib
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from hash_packages import lines_of  # noqa: E402

VALIDATOR = pathlib.Path(sys.argv[1]).resolve()
TOOL = VALIDATOR.with_name("auxid" + VALIDATOR.suffix)
LIBRARY = "https://github.com/auxid-org/libauxid"
failures = []


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}\n{detail[-3000:]}")


def git(d, *args):
    return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "protocol.file.allow=always", "-C", d, *args],
                          check=True, capture_output=True, text=True).stdout.strip()


@functools.cache  # One process for each file is slow on Windows.
def hash_of(d, commit):
    return hashlib.sha256(b"".join(lines_of(d, commit, []))).hexdigest()


with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    d = pathlib.Path(tmp).resolve()
    keys = {}
    for name in ("ours", "other"):
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", name, "-f", d / name], check=True)
        keys[name] = (d / f"{name}.pub").read_text().strip()

    # The library, with a release that these tools do not have.
    library = d / "library"
    git(d, "clone", "-q", ROOT / "libauxid", library)
    old = git(library, "rev-parse", "HEAD")
    version = re.search(r"project\(Auxid VERSION ([0-9.]+)", (library / "CMakeLists.txt").read_text())[1]
    text = (library / "CMakeLists.txt").read_text()
    (library / "CMakeLists.txt").write_text(text.replace(f"Auxid VERSION {version}", "Auxid VERSION 9.0.0"), newline="\n")
    git(library, "commit", "-qam", "9.0.0")
    new = git(library, "rev-parse", "HEAD")

    # A package that is only in the table.
    tiny = d / "tiny"
    (tiny / "src").mkdir(parents=True)
    git(d, "init", "-q", tiny)
    (tiny / "CMakeLists.txt").write_text(
        "add_library(tiny STATIC)\ntarget_sources(tiny PUBLIC FILE_SET CXX_MODULES FILES src/tiny.cppm)\ntarget_link_libraries(tiny PUBLIC libauxid)\n")
    commits = []
    for i in range(3):
        (tiny / "src/tiny.cppm").write_text(
            f"export module tiny;\n\nimport auxid;\n\nexport namespace tiny\n{{\n  // A number.\n  auto get() -> au::i32 {{ return {i}; }}\n}}\n")
        git(tiny, "add", "-A")
        git(tiny, "commit", "-qm", str(i))
        commits.append(git(tiny, "rev-parse", "HEAD"))

    env = {k: v for k, v in os.environ.items() if not k.startswith("AUXID_PACKAGES")}
    hosted = d / "hosted"
    git(d, "init", "-q", "-b", "table", hosted)
    rewrite = {"GIT_CONFIG_COUNT": "2", "GIT_CONFIG_KEY_0": f"url.{library.as_posix()}.insteadOf", "GIT_CONFIG_VALUE_0": LIBRARY,
               "GIT_CONFIG_KEY_1": "protocol.file.allow", "GIT_CONFIG_VALUE_1": "always"}

    def run(cwd, *args, code=0, cache="cache", table=hosted, key=keys["ours"]):
        done = subprocess.run([TOOL, *args], capture_output=True, text=True, cwd=cwd,
                              env=env | rewrite | {"AUXID_TABLE": str(table), "AUXID_TABLE_KEY": key, "AUXID_CACHE": str(d / cache)})
        out = done.stdout + done.stderr
        expect(f"exit code of {args}", done.returncode == code, f"{done.returncode}\n{out}")
        return out

    tool = run(d, "version").split()[1].rstrip(",")

    def body(serial, library_hash=None, supported=("9.0.0", version), extra="", form="1", later=""):
        return (f'format = "{form}"\nserial = "{serial}"\n\n[tools]\n"0.0.1" = ["1.0.0"]\n"{tool}" = [{", ".join(f"{chr(34)}{s}{chr(34)}" for s in supported)}]\n\n'
                f'[libauxid]\n"9.0.0" = "{new}"\n"{version}" = "{old}"\n\n["sha256 libauxid"]\n"{new}" = "{library_hash or hash_of(library, new)}"\n'
                f'"{old}" = "{hash_of(library, old)}"\n\n["package tiny"]\nname = "tiny"\nabout = "Small"\nurl = "{tiny.as_posix()}"\nlicense = "MIT"\n'
                f'target = "tiny"\nmodules = ["tiny"]\n{extra}\n["versions tiny"]\n{later}"9.9.9" = "{commits[2]}"\n"9.0.0" = "{commits[1]}"\n"{version}" = "{commits[0]}"\n\n'
                f'["sha256 tiny"]\n' + "".join(f'"{c}" = "{hash_of(tiny, c)}"\n' for c in commits))

    def sign(text, key="ours", space="auxid-table"):
        (d / "body").write_text(text, newline="\n")
        (d / "body.sig").unlink(missing_ok=True)
        subprocess.run(["ssh-keygen", "-q", "-Y", "sign", "-f", d / key, "-n", space, d / "body"], check=True, capture_output=True)
        return text + (d / "body.sig").read_text()

    def publish(text):
        (hosted / "auxid.table").write_text(text, newline="\n")
        git(hosted, "add", "-A")
        git(hosted, "commit", "-qm", "t", "--allow-empty")

    # What is refused. Each time with a cache of its own, so that there is no good one from before.
    good = sign(body(5))
    signature = good[good.index("-----BEGIN"):]
    middle = len(signature) // 2
    bad = {
        "changed": (good.replace("Small", "Smell"), "not signed"),
        "not signed": (body(5), "not signed"),
        "another key": (sign(body(5), "other"), "not signed"),
        "for something else": (sign(body(5), space="file"), "not signed"),
        "text after the signature": (good + '[tools]\n"x" = "y"\n', "not signed"),
        "text before it": ('"x" = "y"\n' + good, "not signed"),
        "a damaged signature": (body(5) + signature[:middle] + ("A" if signature[middle] != "A" else "B") + signature[middle + 1:], "not signed"),
        "half a signature": (body(5) + signature[:middle] + "\n-----END SSH SIGNATURE-----\n", "not signed"),
        "an empty signature": (body(5) + "-----BEGIN SSH SIGNATURE-----\n-----END SSH SIGNATURE-----\n", "not signed"),
        "empty": ("", "could not be fetched"),
        "another format": (sign(body(5, form="2")), "needs newer tools"),
        "older than these tools": (sign(body(0)), "needs newer tools"),
    }
    for i, (name, (text, why)) in enumerate(bad.items()):
        publish(text)
        out = run(d, "packages", cache=f"bad{i}")
        expect(f"refused: {name}", why in out and "versions of this release are used" in out and "tiny" not in out, out)
        expect(f"not kept: {name}", not (d / f"bad{i}/table").exists())
    publish(good)
    expect("no key of ours", "not signed" in run(d, "packages", cache="x", key=keys["other"]))
    expect("turned off", "tiny" not in run(d, "packages", cache="x", table="none"))

    # A good one, and then older or bad ones.
    out = run(d, "packages", "small")
    expect("a good one", out == "tiny 9.0.0  Small. MIT\n", out)
    expect("the packages of the release are there too", "iamath" in run(d, "packages"))
    publish(sign(body(4)))
    out = run(d, "packages", "small")
    expect("an older one", "older than the one that is known already, so the last good one is used" in out and "tiny 9.0.0" in out, out)
    out = run(d, "packages", "small", table=d / "nowhere")
    expect("no network", "could not be fetched, so the last good one is used" in out and "tiny 9.0.0" in out, out)
    (d / "cache/table").write_text(good.replace("Small", "Smell"))
    expect("a changed cache", "tiny" not in run(d, "packages", table=d / "nowhere"))
    publish(sign(body(6, extra='later = "x"\n')))
    expect("a package for newer tools", "tiny" not in run(d, "packages"))
    publish(sign(body(7, supported=(version,))))
    out = run(d, "packages", "small")
    expect("only what these tools support", f"tiny {version} " in out, out)

    # New projects.
    publish(sign(body(8, library_hash="0" * 64)))
    out = run(d, "new", "executable", "Tampered", "--yes", code=2)
    expect("another libauxid than was tested", "SHA-256 differs" in out and not (d / "Tampered/libauxid").exists(), out)
    publish(sign(body(9)))
    run(d, "new", "executable", "Newest", "--yes")
    expect("the newest tested one", git(d / "Newest/libauxid", "rev-parse", "HEAD") == new)
    run(d, "new", "executable", "User", "--yes", "--auxid=bundled")
    p = d / "User"
    expect("the one of the release", git(p / "libauxid", "rev-parse", "HEAD") == old)

    # A package fits to the Auxid of the project. The project keeps the table, so other computers can check it.
    out = run(p, "add", "package", "tiny", "--agent")
    expect("a hosted package", f"made packages/tiny, version {version}" in out and "changed packages/auxid.table" in out, out)
    code = p / "src/cpp/User.cpp"
    text = code.read_text()
    code.write_text(text.replace("module User;\n", "module User;\n\nimport tiny;\n").replace(
        "static_cast<i64>(value) * 2", "static_cast<i64>(value) * 2 + tiny::get() - tiny::get()"))
    git(p, "add", "-A")
    git(p, "commit", "-qm", "mine")

    out = run(p, "update", "--agent")
    expect("update", f"changed libauxid from {version} to 9.0.0\n" in out and "changed packages/tiny to 9.0.0\n" in out, out)
    expect("updated", git(p / "libauxid", "rev-parse", "HEAD") == new and git(p / "packages/tiny", "rev-parse", "HEAD") == commits[1])
    out = run(p, "update", "--agent")
    expect("nothing to update", "libauxid 9.0.0 is the newest" in out and "tiny 9.0.0 is there already" in out and "changed" not in out, out)
    away = {"cache": "elsewhere", "table": d / "nowhere"}
    out = run(p, "validate", **away)
    expect("another computer knows it", "0 errors" in out and "fetched" not in out, out)
    kept = p / "packages/auxid.table"
    text = kept.read_text()
    kept.write_text(text, newline="\r\n")
    out = run(p, "test", "--agent", **away)
    expect("with the line ends of Windows", "tests: PASSED" in out, out)
    kept.write_text(text.replace("Small", "Smell"), newline="\n")
    out = run(p, "build", code=2, **away)
    expect("a changed table in the project", "is not signed by IASoft" in out and "cannot be checked" in out, out)
    kept.write_text(text, newline="\n")

    # A later version of a package for the same Auxid, and a package that needs it.
    big = d / "big"
    big.mkdir()
    git(d, "init", "-q", big)
    (big / "CMakeLists.txt").write_text("add_library(big INTERFACE)\n")
    git(big, "add", "-A")
    git(big, "commit", "-qm", "big")
    at = git(big, "rev-parse", "HEAD")
    more = (f'\n["package big"]\nname = "big"\nabout = "Large"\nurl = "{big.as_posix()}"\nlicense = "MIT"\ntarget = "big"\nneeds = ["tiny"]\n'
            f'\n["versions big"]\n"9.0.0" = "{at}"\n\n["sha256 big"]\n"{at}" = "{hash_of(big, at)}"\n')
    publish(sign(body(10, later=f'"9.0.0.1" = "{commits[2]}"\n') + more))
    out = run(p, "add", "package", "big", "--agent")
    expect("the newest for the same Auxid", "changed packages/tiny to 9.0.0.1\n" in out and "made packages/big, version 9.0.0," in out, out)
    expect("it stays the newest", "tiny 9.0.0.1 is there already" in run(p, "add", "package", "tiny"))
    git(p, "add", "-A")
    git(p, "commit", "-qm", "big")

    # What somebody changed stays.
    (p / "libauxid/README.md").write_text("mine\n")
    expect("changes in libauxid", "changes of yours" in run(p, "update", code=2))
    git(p / "libauxid", "commit", "-qam", "mine")
    expect("a commit of their own", "no known release" in run(p, "update"))
    git(p / "libauxid", "checkout", "-q", old)
    git(p / "libauxid", "commit", "-q", "--allow-empty", "-m", "mine")
    mine = git(p / "libauxid", "rev-parse", "HEAD")
    expect("a commit of an older one", "no known release" in run(p, "update") and git(p / "libauxid", "rev-parse", "HEAD") == mine)
    git(p / "libauxid", "checkout", "-q", old)
    publish(sign(body(11, library_hash="0" * 64)))
    out = run(p, "update", code=2)
    expect("an update to something else", "SHA-256 differs" in out and git(p / "libauxid", "rev-parse", "HEAD") == old, out)

    # The tool that makes the table, and the real contents of it.
    real = d / "real.git"
    git(d, "init", "-q", "--bare", real)
    (d / "signers").write_text(keys["ours"] + "\n")

    def make(*args, code=0):
        done = subprocess.run([sys.executable, ROOT / "tools/table.py", *args], capture_output=True, text=True,
                              env=env | {"AUXID_TABLE": str(real), "AUXID_TABLE_SIGNERS": str(d / "signers"), "AUXID_TABLE_OUT": str(d / "out")} |
                              {f"GIT_{who}_{what}": "a@b.c" for who in ("AUTHOR", "COMMITTER") for what in ("NAME", "EMAIL")})
        out = done.stdout + done.stderr
        expect(f"exit code of table.py {args}", done.returncode == code, f"{done.returncode}\n{out}")
        return out

    if os.name == "nt":
        expect("not on Windows", "needs macOS or Linux" in make("check", code=1))
    else:
        expect("a key that is not ours", "not in table/signers.pub" in make("sign", str(d / "other"), code=1))
        make("sign", str(d / "ours"))
        expect("published", "published" in make("publish") and "signed, serial" in make("check"))
        expect("published twice", "already" in make("publish", code=1) and "already" in make("make", code=1))
        expect("a real table", "iamath" in run(d, "packages", cache="real", table=real) and (d / "real/table").exists())

print(f"{len(failures)} problems")
print("\n".join(failures))
sys.exit(bool(failures))
