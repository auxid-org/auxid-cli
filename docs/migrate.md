# Moving an existing project to Strict

`auxid-migrate` shows how far a project is from Strict, and helps to get there in small steps. It never changes your code unless you ask it to, and says nothing about style: names, layout and return types stay as you like them. Run it from the top of the project, with a build directory that has a `compile_commands.json`:

```bash
auxid-migrate report -p=build --exclude=third_party/
```

`auxid migrate report` does the same, and makes the build directory.

The report has:

- **How many functions would pass as Strict today**, without a change, and which files can get `AU_PROFILE(strict)` right now.
- **What stands in the way, by whose move it is:** your own code, calls to other libraries, library functions that the validator does not know, and C++ that the validator cannot check yet. Only the first is about your code. A call to another library needs a wrapper with trusted code, once for all callers.
- **The biggest gains**, one after another: what to do, how many functions it is in, and how many of all pass after it.
- **The files, in the order that pays off.** A Strict file can only rely on Strict and Trusted files, so what others use comes first, and a header stays together with its source file. After that, those with many users and few places to change come first. This is a rough guide: it counts places, not how hard they are.

`--json` prints the same for tools, and `--agent` is for AI agents: instead of an overview, it names the files to work on next, with every place in them and how such code is usually fixed. `check --agent` is short in the same way. Then keep it from getting worse:

```bash
auxid-migrate baseline -p=build src/core
```

```bash
auxid-migrate check -p=build
```

`baseline` writes the problems of today into `auxid-baseline.json`, for all files or only for some. Commit that file. `check` then fails only for new problems, so CI can use it from the first day. It exits with 0, 1 for new problems, or 2 if something could not be read.

- **Code can move**, within a file or to another name, because the baseline has no line numbers. If the same problem is in a file several times and one is added, `check` lists all of them and says how many are new.
- **What is fixed stays fixed** once you run `baseline` again. It refuses to add new problems, unless you pass `--accept-new`.
- **Writing a lifetime can show problems** that were there before, because the function can now be looked into. They do not count as new.
- **Only C++ is read.** The last line says how many compiled files were read, and how many C files were left out. A name that is in nothing that was read is an error, so a wrong name cannot pass.
- **Use the same platform and the same version of the validator** for `baseline` and `check`. Another standard library or a newer validator finds other things. The baseline has the version in it, and `check` says if it is another one.
- **Every file is read by itself**, so files are not compared with each other. `auxid-validator check` with all files does that.

On [Auxid](https://github.com/auxid-org/libauxid), all 1579 functions of the library pass, without the vendored code. That leaves out functions that are trusted as a whole, and 35 reports about classes and other declarations, such as unions and raw pointers in fields, which are not in that number. It also counts what `AU_UNSAFE` marks as trusted, so it shows how much of the language is covered, not how much of Auxid is proven safe. The number is for a build with the library's own checks turned on.

## What it can write for you

```bash
auxid-migrate fix -p=build
```

This writes only what follows from the code:

- **Lifetimes.** For a function that returns a borrow, it marks every parameter that could be the source, and takes away each one that the function also passes without. A class that keeps a borrow in one field gets `AU_LIFETIME`, with the marks on its constructors and on the functions that return it.
- **`AU_PROFILE(strict)`**, in files where everything passes and that only use Strict and Trusted files.

```
src/text.h:9
  - const std::string &pick(const std::string &a, const std::string &b);
  + const std::string &AU_IN(a) pick(const std::string &AU_IN(a) a, const std::string &b);
```

It first shows every line that it would change. Add `--write` to do it. Before that, the validator reads the whole project with the new text, and the machine code has to be the same as before, as for `remove` below.

- **Look at the lifetimes before you keep them.** They say what the code does today, and callers will rely on them. If a function may return something else later, write that instead.
- **It decides nothing where the validator finds another problem in the same function**, because then the validator may not have seen all of it. It says how many lifetimes are left for a person. The same goes for a class with several borrowed fields, for code in macros, and for a function whose code is not in the project.
- **It never writes `AU_TRUSTED`**, since nobody has checked a reason for it.
- **It can show real mistakes** that were hidden, because callers can now be looked into. It lists them.
- **The include path must have Auxid's `include` directory.** Module units need an `#include` of Auxid that is already there.

`auxid-validator check --json` has the same places in `offer`, for editors and agents that want to choose themselves.

## And out again

You can leave at any time:

```bash
auxid-migrate remove -p=build
```

It takes every annotation and the `#include <auxid/validator.hpp>` out of the project, and leaves the rest of each line as it was. That is safe because the annotations are nothing to a compiler, and it does not take that on trust: every file that has some is compiled with and without them, and the machine code has to be the same, byte by byte. If it is not, or if a file does not compile, nothing is changed and it says where.

It first only says what it would do. Add `--write` to do it.

- **It only touches your project**, not build directories, `--exclude`, `--believe` or other repositories inside it.
- **`AU_REQUIRES`, `AU_ENSURES`, `AU_INVARIANT` and `AU_ASSERT` go too.** If a build has `RIGID_RUNTIME_VALIDATION` on, they are real checks, so `remove` refuses. Use the commands of a build without it.
- **The Auxid library is real code**, such as `Option` and `Vec`, and stays. `remove` says how many files use it.
- **It needs the project to be built with Clang**, because only that can compare without touching your files.

On Auxid itself, 738 annotations in 19 files go, and all 26 compiled files keep the same machine code.
