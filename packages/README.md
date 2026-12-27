# Packages

One file for each library that `auxid add package` offers. Only libraries by IASoft are in here.

A commit goes into `[versions]` only after `auxid validate` found nothing in it, with these tools, as Strict, and its tests passed. Leave old versions in: projects that use them are checked against this list. The newest is first.

The name of a version is the version of libauxid that it was tested with, such as `0.15.8`. When a package changes and libauxid does not, the new version gets a fourth number: `0.15.8.1`, and then `0.15.8.2`.

Several packages can come from one repository. Then each has the same `folder`, the same `[versions]`, and these keys:

- `parts_variable`: the CMake variable that says which parts to build. `parts` has this one and those that it needs, in that order
- `code`: the folder with the source of this part, for `auxid help`
- `replaced_by`, in the file of an older package: the names to use now. It stays on the list for the projects that have it

Two more keys are for a package that does not stand alone:

- `needs`: other packages of this list. `auxid add package` adds them first, at their newest version for the same libauxid, so each of them needs one
- `submodules`: git submodules in it that a build needs. Its `libauxid`, and what `needs` brings, are not among them, because the project has those

## Publishing

The tools bring this list, and also read it from a hosted table, so a new version needs no release. [table/README.md](../table/README.md) says how it is signed and published.

## Hashes

`[sha256]` has the hash of the files of every commit in `[versions]`. `auxid add package`, `auxid build` and `auxid validate` compare it with what was downloaded, and stop if it differs. After adding a commit, run `python3 tools/hash_packages.py`, which downloads it and writes its hash. With `--check` it only compares.

The hash is the SHA-256 of a list with one line for each file, in the order of `git ls-tree -r`: its mode, the SHA-256 of its content, and its path. The files of the `submodules` are in it too. Another submodule has its commit in place of the hash.
