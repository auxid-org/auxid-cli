<div align="center">
  <img src="https://img.shields.io/badge/license-Apache_2.0_OR_MIT-darkblue.svg" alt="License"/>
  <img src="https://img.shields.io/badge/standard-C%2B%2B20-darkred.svg" alt="C++ Standard"/>
  <img src="https://img.shields.io/badge/compiler-Clang_21+-darkgreen.svg" alt="Compiler"/>
  <img src="https://img.shields.io/badge/platforms-Linux | Windows | macOS-darkslateblue.svg" alt="Platforms"/>

  <p style="padding-top: 0.2rem;">
    <b>auxid-cli: The Tools of the Rigid C++ Platform</b>
  </p>
</div>

`auxid` is one command for writing safer C++20: it makes projects, checks borrows, lifetimes and threads with rules much like Rust's, proves functions, finds out why a program crashes, and moves existing code over step by step. Your own compiler still builds the program.

It works with [Auxid](https://github.com/auxid-org/libauxid), the library, and checks against the [Rigid C++](https://github.com/I-A-S/Rigid-Cpp) contract.

## Use of AI in auxid-cli

These tools are a part of [Auxid](https://github.com/auxid-org/libauxid), IASoft's effort to build a platform that lets AI agents write safer and more stable code. **Human engineers make the design and architectural decisions and direct the agents that write the actual code.** As our [AI-Human Map](AI-Human-Map.md) shows, **nearly all of auxid-cli was written this way: by agents, led by IASoft engineers.**

We're watching with curiosity how AI is shaping our industry. It's already a core part of software engineering, and we seem to be heading towards a future where agents write most production code.

## Status

It works end to end, but it is young. The borrow checking **must not be described as sound yet**, and [these are the reasons](docs/validator.md#what-is-missing).

## Quick start

For macOS on ARM64, and Linux on x64 as new as Ubuntu 24.04:

```bash
curl -fsSL https://raw.githubusercontent.com/auxid-org/auxid-cli/main/install.sh | sh
```

For Windows 10 or newer on x64, in PowerShell:

```powershell
irm https://raw.githubusercontent.com/auxid-org/auxid-cli/main/install.ps1 | iex
```

It goes into `.auxid` in your home folder, and needs no administrator rights. Run the same line again to update, and delete that folder to remove it. The archives are also on the [release page](https://github.com/auxid-org/auxid-cli/releases). For other systems, [build it](#building-and-testing).

To compile projects you also need Clang (`brew install llvm` on macOS, version 21 or newer on Linux, version 22 or newer and the Visual Studio Build Tools on Windows), CMake 3.28 or newer, Ninja and git. `auxid doctor` says what is missing.

```bash
auxid new executable Hello
```

It asks for the rest, such as the license.

```bash
cd Hello && auxid run
```

```bash
auxid validate && auxid test
```

## What's in it

### Commands

| Command | Does |
|---------|------|
| `new [type] [name]` | Makes a project with Auxid that builds, has tests, and passes as Strict. [More](docs/auxid.md#new-projects-and-files) |
| `add class`, `source`, `test` | Makes a file in it, with everything around the code. [More](docs/auxid.md#new-projects-and-files) |
| `add package <name>` | Adds a library by IASoft that was validated. [More](docs/auxid.md#packages) |
| `packages [words]` | Lists those libraries |
| `update` | Moves Auxid and the packages of a project to the newest tested versions. [More](docs/auxid.md#versions) |
| `build [targets]` | Compiles the project |
| `test [name]` | Compiles it, and runs its tests |
| `run [program] [-- arguments]` | Compiles it, and starts it |
| `validate [files]` | [Checks](docs/validator.md) the project, or some files or folders of it |
| `prove` | Also checks the [Lean proofs](docs/validator.md#how-proofs-are-checked) of functions that have one |
| `report` | Also lists trusted code with its reasons, and what needs a proof |
| `explain [rule]` | Says what a rule wants, and how such code is usually fixed |
| `edit replace`, `rename`, `show`, `uses`, `undo` | [Changes code by its name](docs/auxid.md#changing-code), and checks the result |
| `migrate report`, `baseline`, `check`, `fix`, `remove` | [Moves an existing project](docs/migrate.md) to Strict, and out again |
| `debug why`, `who`, `hang` | [Asks one question about one run](docs/debug.md) of a program |
| `help <topic>` | Looks something up, offline: a rule, a guide, or a part of the library such as `String::append` |
| `doctor` | Says what is missing on this computer |

`auxid` makes the build directory that the checks need in `out/auxid`, with the right compiler, flags and modules, and keeps it up to date. The exit code is 0 if everything passed, 1 if something was found, and 2 if something could not be checked. `--agent` makes the output short and complete [for AI agents](docs/validator.md#output-for-ai-agents).

Each tool is also a program of its own, for projects that do not want `auxid`:

| Tool | Does | More |
|------|------|------|
| `auxid-validator` | Checks and proves code | [docs/validator.md](docs/validator.md) |
| `auxid-migrate` | Moves a project to Strict, and out again | [docs/migrate.md](docs/migrate.md) |

[docs/auxid.md](docs/auxid.md) is the manual of `auxid`, with the settings that a project can have. [docs/rules.md](docs/rules.md) says what Strict code may do, and what that is meant to guarantee. [docs/checks.md](docs/checks.md) lists every report with examples.

### Source folders

| Folder | Has |
|--------|-----|
| [src/cli](src/cli) | `auxid` |
| [src/validator](src/validator) | `auxid-validator` |
| [src/migrate](src/migrate) | `auxid-migrate` |
| [src/shared](src/shared) | What more than one tool needs |
| [templates](templates) | The projects that `auxid new` makes |
| [include](include) | The macros. Auxid has a copy |
| [tests](tests) | One folder for each tool |

## Building and testing

You need CMake 3.28 or newer, Ninja, Python 3, and Clang 23 or newer. On macOS that is `brew install llvm`, on Ubuntu and Debian it comes from [apt.llvm.org](https://apt.llvm.org). Proofs also need [Lean](https://lean-lang.org), through `elan`.

```bash
git submodule update --init
cmake --preset auxid-arm64-darwin
cmake --build --preset auxid-arm64-darwin --config Release
ctest --preset auxid-arm64-darwin -j4
```

The programs are in `out/build/auxid-arm64-darwin/bin/Release`. They use files from this source tree and from their build directory when they run, so keep both. To get a folder that works by itself:

```bash
cmake --install out/build/auxid-arm64-darwin --config Release --component auxid --prefix ~/.auxid
```

`cmake --list-presets` shows the presets for other platforms. On Windows, run these in the "x64 Native Tools Command Prompt" of Visual Studio, with the preset `auxid-x64-windows-clang`. Linux and Windows on x64 are tested on every push, and macOS on ARM64 for every release. CMake downloads the source of Clang 23.1.8 (180 MB, 2.5 GB unpacked) and builds the parts that the validator uses, so the first build takes a while. To reuse source that you already have, add `-DFETCHCONTENT_SOURCE_DIR_LLVM=<path of llvm-project>`.

After changing code, commit it and run `python3 tools/authorship_map.py` to update the [AI-Human Map](AI-Human-Map.md). CI checks that it is up to date.

## Dependencies

- [Auxid](https://github.com/auxid-org/libauxid), as a git submodule
- [LLVM and Clang](https://github.com/llvm/llvm-project), whose source CMake downloads. The validator uses parts of it
- [Lean](https://lean-lang.org), only for proofs

## License

Copyright © 2026 IASoft (PVT) LTD. Licensed under either of, at your option:

- the [Apache License, Version 2.0](LICENSE-APACHE)
- the [MIT License](LICENSE-MIT)

Unless you explicitly state otherwise, any contribution you submit for inclusion in this project is licensed as above, without any additional terms or conditions.
