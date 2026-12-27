# The auxid command

One command for every tool of Auxid. What the tools themselves can do is in guides of their own, such as [the validator](validator.md).

## Commands

| Command | Does |
|---------|------|
| `new [type] [name]` | Makes a project with Auxid that builds, has tests, and passes as Strict. |
| `add class`, `source`, `test` | Makes a file in it, with everything around the code. |
| `add package <name>` | Adds a library by IASoft that was validated. [More](#packages) |
| `packages [words]` | Lists those libraries |
| `update` | Moves the Auxid and the packages of the project to the newest tested versions. [More](#versions) |
| `build [targets]` | Compiles the project |
| `test [name]` | Compiles it, and runs its tests |
| `run [program] [-- arguments]` | Compiles it, and starts it |
| `profile [program] [-- arguments]` | [Says where it spends](#why-is-it-slow) its time, or its memory |
| `edit replace`, `rename`, `show`, `uses`, `undo` | [Changes code by its name](#changing-code), and checks the result |
| `validate [files]` | [Checks](validator.md) the project, or some files or folders of it |
| `prove` | Also checks the [Lean proofs](validator.md#how-proofs-are-checked) of functions that have one |
| `report` | Also lists trusted code with its reasons, and what needs a proof |
| `explain [rule]` | Says what a rule wants, and how such code is usually fixed |
| `migrate report`, `baseline`, `check`, `fix`, `remove` | [Moves an existing project](migrate.md) to Strict, and out again |
| `debug why`, `who`, `hang` | [Asks one question about one run](debug.md) of a program |
| `help <topic>` | Looks something up, offline: a rule, a guide, or a part of the library such as `String::append` |
| `doctor` | Says what is missing on this computer |

`auxid` makes the build directory that the checks need in `out/auxid`, with the right compiler, flags and modules, and keeps it up to date. The exit code is 0 if everything passed, 1 if something was found, and 2 if something could not be checked. `--agent` makes the output short and complete [for AI agents](validator.md#output-for-ai-agents).

## New projects and files

`auxid new` asks for a name, type, description, author and license, which Auxid to use, and whether you want tests and a git repository. Each of them is also an option, and what you give is not asked. Without a terminal, as in CI or for an AI agent, nothing is ever asked:

```bash
auxid new executable Hello --license=mit --description="Says hello." --yes
```

`auxid new --help` lists all options, types and licenses. The project gets the newest version of Auxid that was tested with these tools, as a git submodule in `libauxid`. `--auxid=bundled` takes the one that these tools were built with, which needs no [table](#versions), `--auxid=latest` the newest release, and `--auxid=<url>#<tag>` any other. Its `AGENTS.md` tells AI agents how to work in it.

```bash
auxid add class HttpClient --about="Sends requests to one server."
```

This makes the interface, the source and a test, with the license header, module lines and namespace, and adds them to `CMakeLists.txt`. `auxid add source <name>` is for functions, and `auxid add test <name>` for more tests. What it makes builds and passes as Strict before you write a line. `--agent` prints only the files, each with the line where the code goes.

## Building, testing and running

```bash
auxid build
```

`auxid build`, `auxid test` and `auxid run` compile what has changed, with CMake and Ninja, and print only what matters: the problems, and in the end the programs, the number of tests, or what the program prints. All files with errors are reported at once. Warnings of libraries that are not yours are left out.

- They make a debug build, and `--release` one with optimization. Checks such as those of indexes are in both
- If the project has a `CMakePresets.json`, the preset whose name ends like this computer is used, such as `Hello-arm64-darwin` or `Hello-x64-linux`. `--target=arm64-linux` takes the one for another system, and `--preset=<name>` any. Without presets, everything goes to `out/build/auxid`, and is compiled with the Clang of the validator
- `auxid test parser` only runs tests with `parser` in their name, also inside a program that uses `auxid.test`. What comes after `--` goes to CTest
- `auxid test` also runs the program on the [cases](#cases), and compares what it prints
- `auxid run` starts the program that is called like the project, or the one that is named. What comes after `--` goes to it. The exit code is the one of the program, and if it crashes, the last line says how to find out where
- The exit code of `build` and `test` is 1 if something is wrong with the code, and 2 if nothing could be compiled or tested at all
- `--agent` prints one line for each problem

`auxid validate` has a build directory of its own, because it compiles the modules in another way.

## Cases

A case is one run of the program: what it gets, and what it should print. `auxid test` runs all cases in the files `tests/cases/*.txt`, next to the unit tests, and shows the first line that differs. For a program that adds up numbers:

```
Text before the first case is a comment.

=== adds
--- in
1
2
--- out
3

=== refuses a word
--- in
1
two
--- out
line 2: not a number
--- exit 1

=== reads a file, with a long line and no line break at its end
--- args --file "my numbers.txt"
--- file my numbers.txt escaped
1
\{0*1000}7\
--- out
8
```

- Write them **from the task and before the code**, at least one for each sentence of the task. Work out what is expected by hand. An expected output that was copied from the program only says that the program does what it does
- Think of what the task does not show: no input, an empty line, a missing line break at the end, `\r`, a tab, `-0`, the largest number and one more, a mistake in the first, a middle and the last place, and a line that is very long
- `out`, `err` and `exit` are compared exactly. An exit code other than 0 has to be expected. Without `out` or `err`, what the program prints there is not compared
- `in`, `file`, `out` and `err` can be `escaped`. Then `\n`, `\r`, `\t`, `\0`, `\\` and `\xHH` stand for one character, `\{ab*3}` is `ababab`, and a `\` at the end of a line takes away its line break. A line that starts with `=== ` or `--- ` needs that too: `\x2d-- `
- Empty lines before the next `===` do not count. If the output ends with one, write it as `\n\` in an escaped text
- Each case runs in an empty folder of its own, with its files, for 10 seconds at most
- `--- program <name>` chooses the program, if the project has several
- `auxid validate --sanitize` runs all cases too, with sanitizers. That finds wrong memory use in trusted code, and data races with `--sanitize=thread`
- `auxid test adds` only runs what has `adds` in its name, or in the name of its file

## What no test ran

```bash
auxid test --untested --agent
```

It runs the tests and the cases with Clang's coverage, and then says which code never ran. The first build takes as long as a full one, because it is a separate one in `out/build`.

```
untested src/cpp/parser.cpp:42 never called: auto parse_date(StringView text) -> Option<Date>
untested src/cpp/parser.cpp:77,91 never runs: return fail("too deep");
untested src/cpp/parser.cpp:103 never runs: Word::LessEqual   in: token.word = twice ? Word::LessEqual : Word::Less;
untested: 4 places
```

- For each place, ask what the task says about it, and write that as a case. A test that only runs the code and compares nothing makes the line go away, and finds no mistake
- Some places cannot be reached from outside, such as a check for no memory. They are fine. It is not an error, and there is no number to reach
- `--untested=main` only shows what has changed since that commit, with files that Git does not know yet
- What a crashed program ran does not count. Neither do `tests/` and other libraries
- An error that `AU_TRY` passes on is not shown
- It needs Clang, and the `llvm-cov` and `llvm-profdata` that belong to it

## Fuzzing

```bash
auxid fuzz --against="python3 tests/reference.py"
```

changes the inputs of the [cases](#cases) for 20 seconds, runs the program and another one on each, and shows where they disagree. What it shows is the smallest input that it could find for each difference, written as a case:

```
problem 1: demo and the program to compare with disagree
  demo: exit code 0, line 1 is "0"
  the other: exit code 1, line 1 is "line 1: not a number"
If the task says that the other is right, this is a case for tests/cases:
=== found by fuzz 1
--- in escaped
-\
--- out
line 1: not a number
--- exit 1
```

- The other program can be anything that takes the same arguments and input: a script, an older version, or the program that is being replaced. A new one should be as simple as possible and follow the words of the task, however slow it is. It is worth nothing if it repeats the idea of the program, because then both have the same mistake. So let somebody write it who has not seen the program, such as another agent that only gets the task
- Which of the two is right, only the task says. Both can be wrong
- It tries numbers such as `-0`, `+1` and 9223372036854775808, words that are too long, missing and doubled words and lines, tabs, `\r`, no line break at the end, and parts that repeat 100000 times. It starts from the cases, so the more different things they do, the more it finds
- Without `--against`, it finds crashes, runs that do not end within 10 seconds, and output that is not the same in two runs, as from the order of a `HashMap`
- `--seconds=<number>` searches longer, and `--seed=<number>` tries other inputs. The same seed starts with the same inputs
- The exit code is 1 if something was found

## Why is it slow?

```bash
auxid profile
```

compiles the program with optimization, runs it once, and lists the functions and lines that cost the most time:

```
profile: 0.27 s, and 0.27 s of processor time

functions: own time, and with what they call
 75.8%  75.8%  spin  src/cpp/main.cpp:24
 21.0%  21.0%  count_words  src/cpp/main.cpp:7
  3.2% 100.0%  main  src/cpp/main.cpp:33

lines
 75.8%  src/cpp/main.cpp:28  x = (x >> 1) ^ ((x & 1) != 0 ? 0xEDB88320U : i);
 12.3%  src/cpp/main.cpp:17  seen.insert_or_assign(key, n);
          in au::containers::HashMap<...>::insert
```

- Only your code is listed. What it calls in a library, Auxid included, counts for the line that calls it
- `--memory` lists where the memory comes from that the program had at its peak, and which lines allocate most often. For this, Auxid is compiled without its own allocator
- Only time on a processor counts, in all threads. Waiting for a file, the network or another thread does not, but the first line shows how long the program ran in all
- `--seconds=10` ends a program that does not end by itself, such as a server. So does Ctrl+C. `--top=20` lists more
- Programs and arguments are named as for `auxid run`. `auxid profile TestSuite` looks at the tests
- It looks about 1,000 times a second, so a difference of a few percent means little if the program ran for less than a second
- It has build directories of its own, so the first time takes longer. With `directory` in `[build]`, it takes that one as it is, and lines are only known if that has debug info

It needs no special rights and no other program such as `perf`. A small library is loaded into the program, which looks where its threads are. So it does not work for programs that are linked without shared libraries, nor on Windows yet.

## Changing code

```bash
auxid edit rename String::try_reserve grow_to
auxid edit replace "Square::scaled(int)" < new.txt
```

These know the code like a compiler does, so they find a function by its name and not by its text. That saves an agent steps: in our measurements, a rename took 45% fewer written tokens and 29% fewer steps. Replacing a long function in a large file took half the steps, and a short one saved little.

- `rename` changes a function, class, variable or constant everywhere: with its overloads and overrides, inside macros and templates, and in every module. All changed lines are printed. The same word in comments and strings stays, and so does code that is not compiled on this system or a template that is never used. These are listed, code first
- `replace` puts new text in the place of a whole function or class. It comes as input or with `--file=new.txt`, and is moved to the right like the old one. A comment above it stays
- `show` prints a function or class in the form that `replace` takes, and then what the function uses: its fields, constants and short helpers whole, and the first lines of the longer ones. `uses` lists every place that uses something
- A name can be short, such as `String::append`, as long as it means one thing. Otherwise nothing is changed, and what it can mean is listed. Aliases and template arguments are fine: `Vec<int>::try_reserve`

Afterwards, the project is compiled, and changed files that are Strict are validated. After a rename, every place is looked up once more: if something else has the new name already, the program can compile and call another function. What compiles after a replacement can still be wrong, so it also says which tests have the name.

`auxid edit undo` takes the last edit back, and then the one before. It refuses if a file was changed after that. The exit code is 1 if the files were changed and something is wrong now, and 2 if nothing was changed.

A name that a macro puts together with `##`, and names that another library uses or declares, are not renamed. A template is only understood where it is filled in: if `x.size()` in it can mean two functions, both would need the new name, so nothing is changed.

## Packages

```bash
auxid packages
```

lists the libraries that a project can add, and `auxid packages usb` those with a word. All of them are by IASoft: nobody else can publish one. A version is only on the list after it passed as Strict, and its tests passed.

```bash
auxid add package <name>
```

- The package becomes a git submodule in `packages/`, so git remembers its exact commit. There is no other lock file. It is always the source, never something that was compiled elsewhere
- It is added to `CMakeLists.txt`, linked with the code of the project, and compiled with the same settings, such as the checks of indexes
- `auxid help <name>` lists what it has, and `auxid help <name>::<function>` says more about one
- With `believe` in `auxid.toml`, its marks count as checked. `auxid validate` refuses that if the package was changed, or is at a commit that is not on the list. Then nothing is checked, and the exit code is 2
- What was downloaded has to be exactly what was validated. The list has the SHA-256 of all files of each version, and `auxid add package`, `auxid build` and `auxid validate` stop if it differs, or if a file was changed. This also covers other people's code that a package keeps as a submodule. What the CMake of a package downloads is pinned to a commit or a SHA-256
- Without a version, the newest one that fits is taken: one that was tested with these tools, and that is not newer than the Auxid of the project
- A package that needs others brings them: `auxid add package iavis` adds `iamath` and `iaghi` first
- Some packages are parts of one repository, such as `ianet-http` and `ianet-web`. They share a folder in `packages/` and always have the same version. Only the parts that you add, and those that they need, are compiled
- Run it again for the newest version, or with `<name>@<version>` for another one. The list comes with these tools, so update them first

## Versions

New versions of Auxid and of the packages do not need new tools. `auxid new`, `auxid add package`, `auxid packages` and `auxid update` read a hosted table, which says what was tested with these tools. A project keeps its versions until you run

```bash
auxid update
```

which moves `libauxid` and all packages together. What you changed yourself, or what is at a commit of your own, stays as it is.

- IASoft signs the table, and the public key is inside `auxid`. A table that is not signed, or that is older than one that this computer has seen, is not used
- The table has the SHA-256 of all files of each version, and what is downloaded has to match it
- Without a network, the last good table is used, or what came with these tools. `AUXID_TABLE=none` turns the lookup off
- `auxid build`, `auxid test` and `auxid validate` never look anything up. If a package is newer than these tools, the project gets a copy of the table in `packages/auxid.table`. Commit it: other computers and CI use it to check the package, and check its signature too

[table/README.md](https://github.com/auxid-org/auxid-cli/blob/main/table/README.md) has the details.

## Looking things up

```bash
auxid help HashMap::get
```

This prints the declaration, what is written above it, where it is, and lines of code that use it. It reads the source of the Auxid in `libauxid`, or else of the one that comes with these tools. `auxid help HashMap` lists the members of the class. Names of rules (`bounds`), macros (`AU_IN`) and titles in the docs (`lambdas`) work too, and `auxid help topics` lists all titles. The same guides are pages for `man`: `man auxid`, `man auxid-validator` and `man auxid-migrate`.

## Settings of a project

Options such as `--agent` and `--sanitize` work here too, and beat the settings of the project. Those are in `auxid.toml` at its top, and all of them can be left out:

```toml
[validate]
profile = "strict"
compliance = "error"

[libraries]
believe = ["libauxid/"]     # Checked in its own project.
exclude = ["third_party/"]

[build]
cmake = ["-DMY_OPTION=ON"]
```

| Setting | Means |
|---------|-------|
| `project.name`, `type`, `description`, `author`, `license` | Written by `auxid new`, and used by `auxid add`. The license is an [SPDX](https://spdx.org/licenses/) name, or `proprietary` |
| `validate.profile`, `validate.compliance` | As the options of the validator |
| `validate.stack` | How much stack a thread has, such as `"24K"` in a kernel. The warning [`recursion`](checks.md#recursion) needs it, and takes 8 MB otherwise |
| `validate.goals` | `"off"` leaves out the warning [`missing-goal`](checks.md#missing-goal). It is for projects whose own tests say what is right, such as a comparison with another program. The conditions that are written are still tried |
| `validate.paths` | Only check these files and folders |
| `libraries.exclude` | Other people's libraries. They are treated like system headers: not checked, and Strict code needs a wrapper with trusted code to call them. Strict can hold their classes that are nothing but numbers, such as a vector of three floats |
| `libraries.believe` | Libraries that are checked in a project of their own, such as Auxid. Strict code may call them, and their lifetimes are taken as they are written |
| `build.cmake` | Arguments for CMake, for all build directories that `auxid` makes |
| `build.directory` | Another build directory to use instead. `auxid` does not configure or build that one |
| `sanitize.cmake`, `sanitize.ctest` | Arguments for `--sanitize`, as `--sanitize-cmake` and `--sanitize-ctest` of the validator |

Only `auxid` reads this file. It passes the settings to the other programs as options, so those work without it. A setting that does not exist is an error. The file is [TOML](https://toml.io), of which `auxid` reads what is needed here: tables, texts, lists of texts and comments.

**Only believe what really is checked.** A mistake in a library that is believed is not found here, also not when one of its templates is used with a type of yours. The output says how many files were believed. It is an error if the project turns on the checks of the standard library or of arithmetic, and the library is built without them, because it may have been checked with them. The validator has the same two settings as `--exclude=PATH` and `--believe=PATH`.

It needs CMake, or a `build.directory` with a `compile_commands.json`.

In `out/auxid`, the macro `__auxid_validator__` and the CMake variable `AUXID_VALIDATING` are set. Nothing from that directory is shipped, so a project can leave out what gets in the way there. For example, stack frames are larger than in the real build: `if(NOT AUXID_VALIDATING)` before `-Werror=frame-larger-than=384`.
