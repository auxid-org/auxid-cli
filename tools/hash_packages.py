#!/usr/bin/env python3
"""Writes the SHA-256 of every version in packages/ and table/versions.toml into its [sha256], or with --check says which
are missing or wrong.

It downloads the packages. packages/README.md says what the hash is made of. This is separate from the code in
src/cli/packages.cpp, so that a mistake in one of them shows.

Copyright (C) 2026 I-A-S (ias@iasoft.dev)
Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)

SPDX-License-Identifier: Apache-2.0 OR MIT
"""

import concurrent.futures
import hashlib
import pathlib
import subprocess
import sys
import tempfile
import tomllib

ROOT = pathlib.Path(__file__).resolve().parent.parent
TABLE = ROOT / "table/versions.toml"
LIBRARY = "https://github.com/auxid-org/libauxid"


def git(d, *args):
    return subprocess.run(["git", "-C", str(d), *args], check=True, capture_output=True).stdout


def lines_of(d, commit, needed, before=""):
    files = []
    for entry in git(d, "ls-tree", "-r", "-z", "--full-tree", commit).split(b"\0")[:-1]:
        about, path = entry.split(b"\t", 1)
        files.append((*about.decode().split(), path))
    # All of them from one process, because starting one for each file is slow on Windows.
    ids = "".join(f"{name}\n" for _, kind, name, _ in files if kind == "blob")
    contents = subprocess.run(["git", "-C", str(d), "cat-file", "--batch"], input=ids.encode(), check=True, capture_output=True).stdout
    at = 0
    for mode, kind, name, path in files:
        full = before.encode() + path
        if kind == "blob":
            start = contents.index(b"\n", at) + 1  # After "<id> blob <size>".
            size = int(contents[at:start].split()[2])
            yield f"{mode} {hashlib.sha256(contents[start:start + size]).hexdigest()} ".encode() + full + b"\n"
            at = start + size + 1
        elif full.decode() in needed:
            url = git(d, "config", "--blob", f"{commit}:.gitmodules", f"submodule.{path.decode()}.url").decode().strip()
            with tempfile.TemporaryDirectory() as sub:
                git(sub, "init", "-q")
                git(sub, "fetch", "-q", "--depth=1", url, name)
                yield from lines_of(sub, name, [], full.decode() + "/")
        else:
            yield f"{mode} {name} ".encode() + full + b"\n"


def hashes_of(package, commits):
    with tempfile.TemporaryDirectory() as d:
        git(d, "clone", "-q", "--bare", package["url"], ".")
        return {c: hashlib.sha256(b"".join(lines_of(d, c, package.get("submodules", [])))).hexdigest() for c in commits}


def work(file):
    text = file.read_text()
    data = tomllib.loads(text)
    known = data.get("sha256", {})
    commits = list(dict.fromkeys((data["libauxid"] if file == TABLE else data["versions"]).values()))
    now = hashes_of({"url": LIBRARY} if file == TABLE else data["package"], commits)
    if "--check" not in sys.argv:
        head = text.split("[sha256]")[0].rstrip()
        file.write_text(head + "\n\n[sha256]\n" + "".join(f'"{c}" = "{h}"\n' for c, h in now.items()), newline="\n")
    return [f"{file.name}: {c} is {h}, not {known.get(c)}" for c, h in now.items() if known.get(c) != h]


if __name__ == "__main__":
    files = [*sorted((ROOT / "packages").glob("*.toml")), TABLE]
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        wrong = [w for found in pool.map(work, files) for w in found]
    print("\n".join(wrong) or "every hash is right")
    sys.exit("--check" in sys.argv and bool(wrong))
