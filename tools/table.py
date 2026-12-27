#!/usr/bin/env python3
"""Makes, signs and publishes the hosted table of versions. table/README.md describes it.

usage: table.py make             checks the sources, and shows what changes against the published table
       table.py sign <key>       makes it, and signs it with this private key. ssh-keygen asks for its password
       table.py check [<file>]   says whether a table is signed. Without a file, the published one
       table.py publish          pushes the signed one to the branch `table`

Copyright (C) 2026 I-A-S (ias@iasoft.dev)
Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)

SPDX-License-Identifier: Apache-2.0 OR MIT
"""

import difflib
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import tomllib

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = pathlib.Path(os.environ.get("AUXID_TABLE_OUT", ROOT / "out/table"))
SOURCE = os.environ.get("AUXID_TABLE", "https://github.com/auxid-org/auxid-cli")
SIGNERS = pathlib.Path(os.environ.get("AUXID_TABLE_SIGNERS", ROOT / "table/signers.pub"))
BRANCH = "refs/heads/table"
BEGIN = "-----BEGIN SSH SIGNATURE-----"
FORMAT = "1"
README = "# The table of versions\n\n`auxid` reads `auxid.table` from here. It is made and signed by `tools/table.py` on the branch `main`, so do not edit it.\n"


def git(d, *args, text=None):
    return subprocess.run(["git", "-C", str(d), *args], check=True, capture_output=True, input=text and text.encode()).stdout.decode()


def fetch(d):
    """The commit and the text of the published table, into the repository `d`. Nothing if there is none yet."""
    git(d, "init", "-q", "--bare")
    if not git(d, "ls-remote", SOURCE, BRANCH).strip():
        return None, ""
    git(d, "fetch", "-q", "--depth=1", SOURCE, BRANCH)
    return git(d, "rev-parse", "FETCH_HEAD").strip(), git(d, "show", "FETCH_HEAD:auxid.table")


def serial_of(text):
    return int(tomllib.loads(text.split(BEGIN)[0])["serial"]) if text else 0


def body():
    """The table without a signature. It stops if something in the sources is missing."""
    versions = tomllib.loads((ROOT / "table/versions.toml").read_text())
    known = versions["libauxid"]
    text = [f'format = "{FORMAT}"\nserial = "{versions["serial"]}"\n']

    def add(name, values):
        text.append(f"\n[{name}]\n" + "".join(f"{json.dumps(k)} = {json.dumps(v)}\n" for k, v in values.items()))

    for tool, supported in versions["tools"].items():
        if missing := [v for v in supported if v not in known]:
            sys.exit(f"{tool} supports {missing}, which [libauxid] does not have")
    add("tools", versions["tools"])
    add("libauxid", known)
    if missing := set(known.values()) - set(versions["sha256"]):
        sys.exit(f"no hash for {missing}. Run tools/hash_packages.py")
    add('"sha256 libauxid"', versions["sha256"])
    for file in sorted((ROOT / "packages").glob("*.toml")):
        data = tomllib.loads(file.read_text())
        name = data["package"]["name"]
        if missing := set(data["versions"].values()) - set(data["sha256"]):
            sys.exit(f"{file.name}: no hash for {missing}. Run tools/hash_packages.py")
        add(f'"package {name}"', data["package"])
        add(f'"versions {name}"', data["versions"])
        add(f'"sha256 {name}"', data["sha256"])
    made = "".join(text)
    tomllib.loads(made)
    return made


def is_signed(text):
    data, _, signature = text.partition(BEGIN)
    keys = re.findall(r"^ssh-ed25519 \S+", SIGNERS.read_text(), re.M)
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / "signers").write_text("".join(f'auxid namespaces="auxid-table" {k}\n' for k in keys))
        (d / "signature").write_text(BEGIN + signature)
        done = subprocess.run(["ssh-keygen", "-Y", "verify", "-f", d / "signers", "-I", "auxid", "-n", "auxid-table",
                               "-s", d / "signature"], input=data.encode(), capture_output=True)
    return bool(signature) and done.returncode == 0


def make():
    with tempfile.TemporaryDirectory() as d:
        _, old = fetch(d)
    now = body()
    before = old.split(BEGIN)[0]
    if now == before:
        sys.exit("the published table has all of this already")
    if serial_of(now) <= serial_of(old):
        sys.exit(f"the published table has serial {serial_of(old)}, so this needs a larger one in table/versions.toml")
    print("".join(difflib.unified_diff(before.splitlines(True), now.splitlines(True), "published", "new", n=1)))
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "body").write_text(now, newline="\n")
    return now


def main():
    if os.name == "nt":
        sys.exit("the ssh-keygen of Windows hangs when it checks a signature, so this needs macOS or Linux")
    match sys.argv[1:]:
        case ["make"]:
            make()
        case ["sign", key]:
            now = make()
            (OUT / "body.sig").unlink(missing_ok=True)
            subprocess.run(["ssh-keygen", "-Y", "sign", "-f", key, "-n", "auxid-table", OUT / "body"], check=True)
            text = now + (OUT / "body.sig").read_text()
            if not is_signed(text):
                sys.exit("this key is not in table/signers.pub")
            (OUT / "auxid.table").write_text(text, newline="\n")
            print(f"signed, serial {serial_of(text)}: {OUT / 'auxid.table'}")
        case ["check", *file] if len(file) < 2:
            with tempfile.TemporaryDirectory() as d:
                text = pathlib.Path(file[0]).read_text() if file else fetch(d)[1]
            if not is_signed(text):
                sys.exit("this table is not signed by a key in table/signers.pub")
            print(f"signed, serial {serial_of(text)}")
        case ["publish"]:
            text = (OUT / "auxid.table").read_text()
            if not is_signed(text) or text.split(BEGIN)[0] != body():
                sys.exit("sign it again: something changed since")
            with tempfile.TemporaryDirectory() as d:
                parent, old = fetch(d)
                if serial_of(text) <= serial_of(old):
                    sys.exit("this one is published already, or a newer one")
                files = [("README.md", README), ("auxid.table", text)]
                tree = git(d, "mktree", text="".join(
                    f"100644 blob {git(d, 'hash-object', '-w', '--stdin', text=t).strip()}\t{n}\n" for n, t in files)).strip()
                set_here = {k: git(ROOT, "config", "--default", "", "--get", k).strip() for k in ("user.name", "user.email")}
                who = [x for k, v in set_here.items() if v for x in ("-c", f"{k}={v}")]
                commit = git(d, *who, "commit-tree", tree, *(["-p", parent] if parent else []), "-m", f"Table {serial_of(text)}").strip()
                git(d, "push", "-q", SOURCE, f"{commit}:{BRANCH}")
            print(f"published, serial {serial_of(text)}")
        case _:
            sys.exit(__doc__)


main()
