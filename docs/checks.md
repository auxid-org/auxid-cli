# Every check of the validator

This lists every report of `auxid-validator`: when it comes, an example, and how to fix the code. Use it to look up the name in brackets at the end of a report, such as `[maybe-empty]`.

- [rules.md](rules.md) says what Strict is meant to guarantee, as numbered rules (**R1** and so on). Here is only what the validator reports.
- [validator.md](validator.md) says how to use the tool and its options.
- `auxid explain NAME` prints a short text about one report.

**No report does not mean that the code is right.** The rules are not proven, and there have been programs that got past them. See [what is only believed](#what-is-only-believed) and [what is missing](validator.md#what-is-missing).

## Contents

- [How to read this](#how-to-read-this)
- [All reports](#all-reports)
- [Borrows](#borrows)
- [Lifetimes in declarations](#lifetimes-in-declarations)
- [Values and pointers](#values-and-pointers)
- [Parts of C++ that Strict refuses](#parts-of-c-that-strict-refuses)
- [Trusted code and other files](#trusted-code-and-other-files)
- [Globals](#globals)
- [Threads](#threads)
- [Build flags](#build-flags)
- [Several files, templates and modules](#several-files-templates-and-modules)
- [Files that were not checked](#files-that-were-not-checked)
- [Advice](#advice)
- [Reports from running code](#reports-from-running-code)
- [Lean proofs](#lean-proofs)
- [The AU_ macros](#the-au_-macros)
- [What is only believed](#what-is-only-believed)

## How to read this

**Errors and warnings.** An error makes the check fail (exit code 1). A warning does not. Exit code 2 means that something could not be checked.

**Where a check applies.** Each file has a profile, from `AU_PROFILE(...)`:

| Word here | Means |
|-----------|-------|
| Strict | Code in files with `AU_PROFILE(strict)`, except the inside of trusted functions and blocks |
| Trusted | Files with `AU_PROFILE(trusted, "reason")`. They are not borrow checked |
| Every file | All files of the project, whatever their profile. System headers and files under `--exclude` are not part of the project |
| Comparison | After all files were read, they are compared with each other. This only sees the files that were given to the same run |

A file without `AU_PROFILE` is Legacy. `--profile=strict` changes that default. Files under `--believe` count as Strict, but are not checked.

**Examples.** `// refused: name` marks a line with that error, and `// warned: name` a line with that warning. Every other line is accepted. The examples leave out the `#include` lines and, if they show no other profile, `AU_PROFILE(strict);`. They are built with the [flags that Strict needs](#build-flags). A line such as `// a.cpp` starts another file.

`not-checked`, `not-compliant` and `not-linked` come once for each file and are printed for its first line. In the examples, the mark is at what causes them.

## All reports

| Report | Kind | Applies to | Rule |
|--------|------|------------|------|
| [`annotation-mismatch`](#annotation-mismatch) | error | Strict, and trusted overrides | R15, R16 |
| [`banned`](#banned) | error | Strict | R6, R33 |
| [`bounds`](#bounds) | error | Strict | R20 |
| [`build-mismatch`](#build-mismatch) | error | Comparison | R36 |
| [`conflicting-borrow`](#conflicting-borrow) | error | Strict | R5 |
| [`copied-lambda`](#copied-lambda) | error | Strict | R27 |
| [`dangling-borrow`](#dangling-borrow) | error | Strict | R3, R8, R11 |
| [`destroyed-global`](#destroyed-global) | error | Comparison | R28 |
| [`enum-range`](#enum-range) | error | Strict | R23 |
| [`exception`](#exception) | error | Strict | R34 |
| [`exception-border`](#exception-border) | error | Strict and trusted code | R34 |
| [`finite-loops`](#finite-loops) | error | Strict, and believed files | R23 |
| [`hidden-borrow`](#hidden-borrow) | error or warning | Believed and trusted classes | R14 |
| [`hidden-code`](#hidden-code) | error | Every file, and more in Strict | R35 |
| [`ignored-result`](#ignored-result) | error | Strict | R34 |
| [`init-order`](#init-order) | error | Comparison | R28 |
| [`invalidated-borrow`](#invalidated-borrow) | error | Strict | R2, R4, R7, R9, R22, R26 |
| [`lean-setup`](#lean-setup) | error | `prove` | |
| [`lean-stale`](#lean-stale) | error | `emit-lean --verify` | |
| [`lifetime-mismatch`](#lifetime-mismatch) | error | Strict | R11, R13 |
| [`likely-bug`](#likely-bug) | warning | Every file | |
| [`link-mismatch`](#link-mismatch) | error | Comparison | R36 |
| [`lost-change`](#lost-change) | error | Strict | |
| [`lost-flag`](#lost-flag) | warning | Strict | |
| [`maybe-empty`](#maybe-empty) | error | Strict | R19, R22 |
| [`missing-case`](#missing-case) | error | Strict | R24 |
| [`missing-goal`](#missing-goal) | warning | Strict, with `--inputs` | |
| [`missing-lifetime`](#missing-lifetime) | error | Strict | R12, R14 |
| [`missing-mark`](#missing-mark) | warning | Trusted code | A1 |
| [`missing-return`](#missing-return) | error | Strict | R24 |
| [`mixed-range`](#mixed-range) | warning | Strict | |
| [`module`](#module) | error | Modules that are imported | R35 |
| [`move-const`](#move-const) | error | Strict | |
| [`move-from-borrow`](#move-from-borrow) | error | Strict | R18 |
| [`mutable-from-shared`](#mutable-from-shared) | error | Strict | R6 |
| [`mutable-global`](#mutable-global) | error | Strict | R28 |
| [`narrowing`](#narrowing) | error | Strict | R23 |
| [`needs-trusted`](#needs-trusted) | error | Strict | R31 |
| [`not-checked`](#not-checked) | warning, or error with `--compliance=error` | Standard and Legacy files | R35 |
| [`not-compliant`](#not-compliant) | warning, or error with `--compliance=error` | Every file, unless `--compliance=off` | |
| [`not-instantiated`](#not-instantiated) | warning | Strict templates | R35 |
| [`not-linked`](#not-linked) | warning, or error with `--compliance=error` | Comparison | R35 |
| [`not-send`](#not-send) | error | Strict, and Comparison | R29 |
| [`not-sync`](#not-sync) | error | Strict, and Comparison | R29 |
| [`not-translatable`](#not-translatable) | error | `emit-lean` and `prove` | |
| [`profile`](#profile) | error | Every file | R30 |
| [`raw-pointer`](#raw-pointer) | error | Strict | R21, R33 |
| [`recursion`](#recursion) | warning | Strict | |
| [`runtime`](#runtime) | error or warning | `--sanitize`, `--failures`, `--orders`, `--inputs` | |
| [`sanitizer`](#sanitizer) | error or warning | `--sanitize`, `--failures`, `--orders` | |
| [`signed-digits`](#signed-digits) | warning | Strict | |
| [`silenced`](#silenced) | warning | `--since=COMMIT` | |
| [`spec`](#spec) | error | Strict, and some in every file | |
| [`switch-default`](#switch-default) | error | Strict | |
| [`trusted-reason`](#trusted-reason) | error | Every file | R31 |
| [`stack-probes`](#stack-probes) | error | Strict on Linux and macOS, and believed files | R23 |
| [`string-end`](#string-end) | error | Strict | R20 |
| [`unchecked-arithmetic`](#unchecked-arithmetic) | error | Strict, and believed files | R23 |
| [`unchecked-call`](#unchecked-call) | error | Strict | R30 |
| [`unchecked-global`](#unchecked-global) | error | Comparison | R28 |
| [`unhardened`](#unhardened) | error | Strict, and believed files | A3, R20 |
| [`uninitialized`](#uninitialized) | error | Strict | R17 |
| [`unknown-library`](#unknown-library) | error | Strict | R32 |
| [`unproven`](#unproven) | error | `prove` | |
| [`unsequenced`](#unsequenced) | error | Strict | R25 |
| [`unsupported`](#unsupported) | error | Strict | R35 |
| [`use-after-move`](#use-after-move) | error | Strict | R18 |
| [`weak-goal`](#weak-goal) | warning | Strict, with `--inputs` | |

## Borrows

A borrow is a reference, a pointer, a view, a span, an iterator, or a capture by reference. All of these are errors in Strict code. [rules.md](rules.md#3-borrows) explains the rules with more examples.

### dangling-borrow

**Reported when** a borrow is used, returned or kept after what it refers to is gone:

- a variable whose block has ended
- a temporary, at the end of the full expression, unless a reference is bound to it directly
- something made in an earlier round of a loop.

A borrow that nobody uses any more is fine.

```cpp
auto too_short() -> std::size_t
{
  std::string_view view;
  {
    const std::string text = "abc";
    view = text;
  }
  return view.size(); // refused: dangling-borrow
}

auto long_enough() -> std::size_t
{
  const std::string text = "abc";
  const std::string_view view = text;
  return view.size();
}
```

**Fix:** declare the owner earlier, or keep and return a value instead of a view. **Rules:** R3, R8, R11.

### invalidated-borrow

**Reported when** a borrow is used after its owner was changed, moved, given a new value, or borrowed in a way that conflicts:

- Changing or moving the owner, or borrowing it mutably, ends every borrow of it. Calling a non-`const` function on an object is a mutable borrow.
- Reading the owner ends the mutable borrows of it.
- Members are apart from each other: changing `x.a` does not end a borrow of `x.b`. All elements of a container are one place.
- In a range-based `for`, the container stays borrowed until the loop ends.
- An iterator ends when its container may have added, removed or moved elements.
- After an `if`, a `switch` or a loop, everything that could have happened counts.

```cpp
auto grown(std::vector<int> &v) -> int
{
  const int &first = v[0];
  v.push_back(1);
  return first; // refused: invalidated-borrow
}

auto copied(std::vector<int> &v) -> int
{
  const int first = v[0];
  v.push_back(1);
  return first;
}
```

**Fix:** change the owner before you borrow, or after the last use of the borrow. Or keep a copy or an index. **Rules:** R2, R4, R7, R9, R22, R26.

### conflicting-borrow

**Reported when**

- one call gets the same thing twice, and can change it through one of them
- something gets a new value that may be a part of what is replaced, as in `node = std::move(node->next)`. The old value may be destroyed first. This is not reported for a `shared_ptr`.

```cpp
auto append(std::string &to, const std::string &what) -> void
{
  to += what;
}

auto twice(std::string &s) -> void
{
  append(s, s); // refused: conflicting-borrow
}

auto twice_with_copy(std::string &s) -> void
{
  const std::string copy = s;
  append(s, copy);
}
```

**Fix:** copy the value out first, or pass two different objects. **Rule:** R5.

### mutable-from-shared

**Reported when**

- something is changed through a `const` reference, a `const` object or a borrow that was only lent for reading
- something is changed through a `shared_ptr`, even if its type is not `const`, because another owner may use the object
- a function returns something that can be changed, made from something that it only got for reading.

```cpp
auto change(const std::shared_ptr<int> &p) -> void
{
  if (p)
    *p = 1; // refused: mutable-from-shared
}

auto change_own(const std::unique_ptr<int> &p) -> int
{
  return p ? *p : 0;
}
```

Many cases of this are already errors of the compiler, such as an assignment to a `const` variable. **Fix:** take a non-`const` reference, or return a new value. For shared objects, use a lock or an atomic. **Rule:** R6.

### copied-lambda

**Reported when** something that can change what it borrows is copied: a lambda that changes a capture by reference, or an object that holds a mutable reference or a `std::span` of non-`const` elements. Copying such a span itself is fine: the copy borrows from the first one. This also covers library functions that make copies, such as `std::vector<T>(n, x)`, `resize`, `assign` and `value_or`.

```cpp
auto counts() -> int
{
  int n = 0;
  auto add = [&n]() -> void { n = 1; };
  auto again = add; // refused: copied-lambda
  again();
  return n;
}

auto moved() -> int
{
  int n = 0;
  auto add = [&n]() -> void { n = 1; };
  auto again = std::move(add);
  again();
  return n;
}
```

**Fix:** move it with `std::move`, or pass it by reference. **Rule:** R27.

## Lifetimes in declarations

A function is checked by itself. So its declaration has to say where a borrow in its result comes from.

### missing-lifetime

**Error in Strict.** Reported when

- a result could borrow from more than one place, and no `AU_IN` says from which. [R12](rules.md#4-signatures) says what holds without `AU_IN`
- a lifetime in the result is on nothing that is passed in, or is not a name
- a class has a member that borrows, without `AU_LIFETIME(a)` on the class and `AU_IN(a)` on the member, or the member names a lifetime that the class does not have
- a class has a base with a lifetime, but does not have the same one
- a function is called, or a function pointer is used, whose declaration is not clear in this way
- a trusted function or block gives out a borrow and does not say where it comes from.

`--json` offers places where an `AU_IN` can be inserted, if the validator could work them out.

```cpp
auto longer(std::string_view a, std::string_view b) -> std::string_view // refused: missing-lifetime
{
  return a.size() > b.size() ? a : b;
}

auto longest(std::string_view AU_IN(t) a, std::string_view AU_IN(t) b) -> std::string_view AU_IN(t)
{
  return a.size() > b.size() ? a : b;
}

struct Line
{
  std::string_view text; // refused: missing-lifetime
};

struct AU_LIFETIME(a) Word
{
  std::string_view AU_IN(a) text;
};
```

**Fix:** write `AU_IN(a)` on the result and on the parameter that it comes from. `AU_IN(self)` is the object, `AU_IN(static)` is valid for the whole program. **Rules:** R12, R14.

### lifetime-mismatch

**Error in Strict.** Reported when

- a function returns a borrow from another place than its `AU_IN` says
- a function stores a borrow where it has to live longer than it does
- something is passed to an `AU_IN(static)` that is not valid for the whole program
- a lambda gives out a borrow of its own copy of a capture.

```cpp
auto wrong(const std::string &AU_IN(a) x, const std::string &AU_IN(b) y) -> const std::string &AU_IN(a)
{
  return x.empty() ? x : y; // refused: lifetime-mismatch
}

auto right(const std::string &AU_IN(a) x, const std::string &AU_IN(b) y) -> const std::string &AU_IN(a)
{
  static_cast<void>(y.size());
  return x;
}
```

**Fix:** if the `AU_IN` is right, borrow from the parameter that it names, or return a value. Only change the `AU_IN` if it is wrong. **Rules:** R11, R13.

### annotation-mismatch

**Error in Strict.** Reported when

- a later declaration of a function, or its definition, has other lifetimes than the first one. A declaration that differs in another file is a [`link-mismatch`](#link-mismatch). So put the lifetimes and marks on the first declaration
- an override has other lifetimes than the function that it replaces. This is also checked in trusted code, unless the base class belongs to the system
- an override asks for more than its base: `AU_NEEDS_TRUSTED`, `AU_NULL_TERMINATED`, `AU_NEEDS_SEND`, `AU_NEEDS_SYNC` or `AU_CALLED_LATER`. Or the base promises a result that ends in `'\0'`, and the override does not
- a function goes into a function pointer, but has lifetimes that the pointer type cannot say. A pointer type has no marks, so only [R12](rules.md#4-signatures) counts there
- the argument for an `AU_CALLED_LATER` parameter is something else than a function or a lambda that is no template, returns a borrow, needs more than its types say, or keeps a borrow of what it gets.

```cpp
auto first(std::string_view AU_IN(a) x, std::string_view AU_IN(b) y) -> std::string_view AU_IN(a);
auto first(std::string_view AU_IN(a) x, std::string_view AU_IN(b) y) -> std::string_view AU_IN(b) // refused: annotation-mismatch
{
  return x.empty() ? y : x; // refused: lifetime-mismatch
}

auto second(std::string_view AU_IN(a) x, std::string_view AU_IN(b) y) -> std::string_view AU_IN(b);
auto second(std::string_view AU_IN(a) x, std::string_view AU_IN(b) y) -> std::string_view AU_IN(b)
{
  return y.substr(x.size());
}
```

**Fix:** copy the marks from the first declaration, or from the base class. **Rules:** R15, R16.

### hidden-borrow

A class that is not checked holds a pointer, a reference or a view, and does not say so with `AU_LIFETIME`.

- **Error** where Strict code uses such a class from a `--believe` library.
- **Warning** at the class in a Trusted file, for its first such member. A pointer to a function does not count. A class that is itself marked `AU_TRUSTED` is left out.

```cpp
AU_PROFILE(trusted, "an example");

struct Name
{
  std::string_view text; // warned: hidden-borrow
};

struct AU_LIFETIME(a) Title
{
  std::string_view AU_IN(a) text;
};
```

**Fix:** mark the class `AU_LIFETIME(a)` and the member `AU_IN(a)`. If the class owns what it points to, give it a destructor and a trusted member with a reason. **Rule:** R14.

## Values and pointers

All of these are errors in Strict code.

### uninitialized

**Reported when**

- a local variable has no first value, or uses itself in it
- a member has no value before the body of a constructor starts, or is used before it has one
- an object is made in a way that leaves a member without a value.

A class whose members all get one, from the class itself or from a constructor, is fine.

```cpp
auto none() -> int
{
  int n; // refused: uninitialized
  n = 1;
  return n;
}

auto some() -> int
{
  int n = 0;
  return n;
}
```

**Fix:** give it a value where it is declared. **Rule:** R17.

### use-after-move

**Reported when** something is used after it was moved from, on any path, or as a whole after a part of it was moved. A new value, `clear()` or `reset()` makes it usable again. A function of your own class with `&&` at the end may keep what it does not move.

```cpp
auto gone(std::string s) -> std::size_t
{
  const std::string t = std::move(s);
  return t.size() + s.size(); // refused: use-after-move
}

auto filled_again(std::string s) -> std::size_t
{
  const std::string t = std::move(s);
  s = "x";
  return t.size() + s.size();
}
```

**Fix:** use it before the move, give it a new value, or copy. **Rule:** R18.

### move-from-borrow

**Reported when** something is moved out of a reference or a container, and does not get a new value before the function returns. `std::exchange`, a new value, `clear()`, `reset()`, or removing the element, such as with `pop_back()`, are all fine.

```cpp
struct Box
{
  std::unique_ptr<int> value;
};

auto take(Box &box) -> std::unique_ptr<int>
{
  return std::move(box.value); // refused: move-from-borrow
}

auto take_and_fill(Box &box) -> std::unique_ptr<int>
{
  return std::exchange(box.value, nullptr);
}
```

**Fix:** use `std::exchange`, or take the object by value. **Rule:** R18.

### move-const

**Reported when** `std::move` is used on a `const` variable. It copies then, although it looks like a move.

```cpp
auto copies() -> std::string
{
  const std::string s = "abc";
  std::string t = std::move(s); // refused: move-const
  return t;
}

auto moves() -> std::string
{
  std::string s = "abc";
  std::string t = std::move(s);
  return t;
}
```

**Fix:** remove the `const` or the `std::move`.

### maybe-empty

**Reported when**

- a `unique_ptr` or `shared_ptr` is followed, and the validator does not know that it owns something
- a function pointer is called that may be null
- an iterator is followed that may be `end()`
- a class promises `AU_INVARIANT(m_p != nullptr)`, and a constructor, an assignment or a mutable borrow could break it. A destructor and an `operator=` of your own cannot rely on that promise. The class may not be an aggregate.

It understands `if (p)`, `!p`, comparisons with `nullptr`, `&&`, `||`, `?:`, loops and early returns. `make_unique` and `make_shared` never return an empty one. It does not understand a result that was stored in a `bool` first, and `AU_ASSERT` does not count as a check.

**Not reported for `std::optional`:** the library stops the program there, if it is built with its own checks (see [`unhardened`](#unhardened)).

```cpp
auto follow(const std::unique_ptr<int> &p) -> int
{
  return *p; // refused: maybe-empty
}

auto follow_if(const std::unique_ptr<int> &p) -> int
{
  if (!p)
    return 0;
  return *p;
}
```

**Fix:** check it right before. For a member that is never empty, write an `AU_INVARIANT`. See [validator.md](validator.md#empty-values-and-bounds). **Rules:** R19, R22.

### string-end

**Reported when** a character of a `std::string` is changed through `s[i]`, also through a reference to it. At `s[s.size()]` is the null that ends the string. The library allows that index even with its own checks, but C++ forbids to change what is there. After that, whoever reads until the null leaves the string. Reading `s[i]` is fine, and so is `v[i] = x` of a vector.

```cpp
auto mark(std::string &s, std::size_t i) -> void
{
  s[i] = 'x'; // refused: string-end
}

auto mark_checked(std::string &s, std::size_t i) -> void
{
  s.at(i) = 'x';
}
```

**Fix:** write `s.at(i) = c`, which stops the program at a wrong index. A loop over all characters can be `for (char &c : s)`. **Rule:** R20.

### bounds

**Reported when** an index into a C array

- is a constant outside the array
- is not a constant, and the compiler cannot check it either: the array is a member of a class, or the element is only named, as in `&a[i]`.

A variable index into an array that is a variable needs the flag `-fsanitize=array-bounds` ([`unchecked-arithmetic`](#unchecked-arithmetic)). `std::array`, `std::vector` and `std::span` check their own index, if the library is hardened.

```cpp
struct Table
{
  int raw[4] = {};
  std::array<int, 4> checked = {};
};

auto unchecked(const Table &t, std::size_t i) -> int
{
  return t.raw[i]; // refused: bounds
}

auto checked(const Table &t, std::size_t i) -> int
{
  return t.checked[i] + t.raw[3];
}
```

**Fix:** use a container or `std::span`, a range-based `for`, or a constant index. **Rule:** R20.

### raw-pointer

A raw pointer can be held, compared and passed on. **Reported when** Strict code

- follows one: `*p`, `p->x`, `p[i]`
- calculates with one: `p + 1`, `++p`
- uses `new` or `delete`
- has a member that is a pointer to something that can be changed
- hands one to a library function that follows it, or makes text from a pointer and a length, or from two pointers
- hands one that can change something to trusted code, outside a trusted block
- passes text to an `AU_NULL_TERMINATED` parameter that is not known to end in `'\0'`, or returns such text from a function with that mark. Known are a literal, `c_str()`, and what has the mark itself.

```cpp
auto length(AU_NULL_TERMINATED const char *text) -> std::size_t
{
  return std::string_view(text).size();
}

auto follows(const int *p) -> int
{
  return p == nullptr ? 0 : *p; // refused: raw-pointer
}

auto unknown_end(const char *text) -> std::size_t
{
  return length(text); // refused: raw-pointer
}

auto known_end(const std::string &text) -> std::size_t
{
  return length("abc") + length(text.c_str());
}
```

**Fix:** use a reference, a `std::span`, a `std::string_view`, or a `unique_ptr` if it owns. **Rules:** R21, R33.

### missing-return

**Reported when** a path of a function that returns a value ends without a `return`, or a `[[noreturn]]` function can return. `main` may end without one.

```cpp
auto sign(int n) -> int
{
  if (n > 0)
    return 1;
} // refused: missing-return

auto whole_sign(int n) -> int
{
  if (n > 0)
    return 1;
  return 0;
}
```

**Fix:** add the missing `return`, or remove `[[noreturn]]`. **Rule:** R24.

### unsequenced

**Reported when** one part of an expression changes what another part uses, and C++ does not say which runs first. C++ does say so for `a.f(b)`, `a[b]`, `a << b`, `a >> b`, `a && b`, `a || b`, `a, b` and assignments, but not for the arguments of a call or for `a + b`. Giving an object to a call by reference is not a change yet, because the call starts after all arguments are there: `resize(v.size(), v)` is accepted.

```cpp
auto next(int &n) -> int
{
  n = n / 2;
  return n;
}

auto unclear(int n) -> int
{
  return next(n) + n; // refused: unsequenced
}

auto clear(int n) -> int
{
  const int first = next(n);
  return first + n;
}
```

**Fix:** split it into two statements. **Rule:** R25.

### ignored-result

**Reported when** nobody looks at the result of a `[[nodiscard]]` function, constructor or type, also inside `?:` or before a comma. It is also reported for `std::remove`, `std::remove_if` and `std::unique`, because they need an `erase`.

```cpp
[[nodiscard]] auto save(int n) -> bool
{
  return n > 0;
}

auto forgets() -> void
{
  save(1); // refused: ignored-result
}

auto says_so() -> void
{
  static_cast<void>(save(1));
}
```

**Fix:** use the result. `AU_TRY(f())` hands an error on to the caller. If it does not matter, write `static_cast<void>(f())`. **Rule:** R34.

### enum-range

**Reported when** a number is cast to an enum that has no fixed type, and is not a constant in the range of that enum. `enum class` always has a fixed type.

```cpp
enum Old
{
  A,
  B,
};

enum class New
{
  A,
  B,
};

auto to_old(int n) -> Old
{
  return static_cast<Old>(n); // refused: enum-range
}

auto to_new(int n) -> New
{
  return static_cast<New>(n);
}
```

**Fix:** give the enum a type, as in `enum class E : int`. **Rule:** R23.

## Parts of C++ that Strict refuses

### banned

**Error in Strict.** Nothing can check these, so they are not allowed. Trusted code may use them.

| Refused | Use instead |
|---------|-------------|
| `union`, and reading a member of one | `std::variant` |
| `reinterpret_cast`, `const_cast`, `dynamic_cast`, and C casts that do the same | `std::bit_cast` of a value |
| A cast between references or pointers, except to the same type, to a base class, or to `void *` | A value, or a virtual function |
| `static_cast<Base &&>(x)`, which moves only a part of `x`. The same with the whole type counts as `std::move` | `std::move` |
| A `mutable` member | A function that is not `const`, or Auxid's `Cell`, `Atomic` or `Mutex` |
| A `unique_ptr` or `shared_ptr` that would be deleted as another type without a virtual destructor, or by another deleter | A virtual destructor |
| `[[assume(...)]]` | Nothing |
| A packed class, by attribute, pragma or flag | Members of the type in the file, and a copy |
| An attribute or pragma that is not in the lists below | |

```cpp
auto bits(float f) -> int
{
  return reinterpret_cast<const int &>(f); // refused: banned
}

auto same_bits(float f) -> int
{
  return std::bit_cast<int>(f);
}

class Cache
{
  mutable int m_hits = 0; // refused: banned
};
```

**Rules:** R6, R33.

#### Attributes that Strict accepts

An attribute that is not here is refused, also one that Clang does not know or ignores. The list is in [written.cpp](../src/validator/written.cpp).

- **Warnings:** `nodiscard`, `warn_unused`, `maybe_unused`, `unused`, `deprecated`, `unavailable`, `availability`, `fallthrough`, `constinit`, `preferred_name`
- **The language:** `alignas`, `final`, `override`, `no_unique_address`, `likely`, `unlikely`, `noreturn` (checked by [`missing-return`](#missing-return))
- **For tools:** `annotate`, `annotate_type`, `suppress`, `lifetimebound`, `lifetime_capture_by`, `_Nonnull`, `_Nullable`, `_Null_unspecified`. The validator does not rely on what the last five say.
- **How code is compiled:** `always_inline`, `noinline`, `hot`, `cold`, `flatten`, `nodebug`, `used`, `retain`, `visibility`, `type_visibility`, `dllexport`, `dllimport`, `abi_tag`, `exclude_from_explicit_instantiation`, `empty_bases`

Some that are refused have a message of their own: `musttail`, `no_sanitize`, `cleanup`, `aligned` (use `alignas`), `nonnull`, `returns_nonnull`, `pure`, `const`, `assume_aligned`, `alloc_align`, `malloc`, `alias`, `ifunc` and `asm` names.

```cpp
[[gnu::pure]] auto promised(int n) -> int // refused: banned
{
  return n;
}

[[nodiscard]] [[gnu::noinline]] auto harmless(int n) -> int
{
  return n;
}
```

#### Pragmas that Strict accepts

- `once`, `push_macro`, `pop_macro`, `warning`, `message`, `region`, `endregion`, `mark`, `intrinsic`
- `GCC` with `diagnostic`, `warning`, `error`, `poison` or `visibility`
- `clang` with `diagnostic` or `unsafe_buffer_usage`

`#pragma GCC system_header` is refused, because the validator would leave out the rest of the file.

### unsupported

**Error in Strict.** The validator does not know how to check this part of C++. The message names it. These are the common cases:

- **Types:** `volatile`, pointers to members, variadic functions and pointers to them, references as template arguments, `std::initializer_list` except as a parameter
- **Classes:** virtual base classes, inherited constructors, more than one lifetime together with a copy function of your own, a class whose copy borrows the original, a class that is used through a base that does not have its lifetimes, an allocator that is not trusted
- **Mutable borrows as values:** a `std::span` of non-`const` elements inside another type or as the result of a lambda, a mutable reference to something that holds borrows itself
- **Functions:** local rvalue references and functions that return one, `goto` and inline assembly, calling a destructor by hand, a `try` around a whole function, `if consteval`, `case` inside another statement of a `switch`
- **Bindings:** `auto [a, b] = x` of arrays and tuples. A `std::pair` and a class with public members are fine
- **Lambdas:** capturing `*this` or an array whose size is not constant
- **Statement expressions** with a loop, a `switch`, `break` or `continue`, or [a `return` in the middle of a larger expression](validator.md#statement-expressions)
- **Loops** that are too complicated to follow, or a range-based `for` over a type of your own whose `end()` is not trusted
- **Trusted blocks** that are left with `break`, `continue` or `goto`
- **`emplace_back`, `make_unique` and similar**, if the constructor that they call cannot be checked as if you had [written the call](validator.md#objects-that-the-library-makes)
- **`shared_ptr`** with its own deleter, or that shares the ownership of another one
- **Globals** with a first value that the compiler cannot compute, and your own `operator new` and `operator delete`, if they are not trusted

```cpp
struct Point
{
  int x = 0;
};

auto by_member(const Point &p) -> int
{
  int Point::*which = &Point::x; // refused: unsupported
  return p.*which; // refused: unsupported
}

auto direct(const Point &p) -> int
{
  return p.x;
}
```

**Fix:** write it in a simpler way, or move it into a small trusted function. **Rule:** R35.

### unknown-library

**Error in Strict.** The validator does not know what this part of the standard library does with borrows, or knows that it has rules that it cannot check:

- **Classes with rules of their own:** `mutex`, `thread`, `condition_variable`, `function`, `weak_ptr`, `bitset`, random distributions, stream buffers and more
- **Functions with rules of their own:** `gcd`, `is_sorted`, `visit`, `get_if`, `invoke`, `apply`, `lock`, `call_once`, and more
- **Iterators** outside [the supported use](validator.md#iterators): in a local variable, a comparison, or an algorithm that the validator knows. Algorithms start at the first iterator of a named container and stop at its `end()`. Of `std::ranges` and `std::views`, only the ones listed there
- **`std::sort`** with a comparison that is not shown to be an order, with floating-point numbers, or of a class whose order nobody vouches for with `AU_SORTABLE`
- **Maps and sets** with a comparison or hash of their own, or whose keys are compared by code that nobody checked, or [made and filled in other ways](validator.md#maps-and-sets)
- **[Streams](validator.md#streams):** other functions than the listed ones
- **`std::clamp`** if its limits are not constants in the right order, `std::from_chars` if it is not given a whole named text, and wrong memory orders of atomics.

A function that is in no list is used by assuming the worst that its type allows. So one with a hidden rule that is missing from the lists is accepted.

```cpp
auto limited(int x, int low, int high) -> int
{
  return std::clamp(x, low, high); // refused: unknown-library
}

auto limited_by_constants(int x) -> int
{
  return std::clamp(x, 0, 100);
}
```

`std::remove`, `std::remove_if` and `std::unique` leave elements at the end that were moved from. They are refused for a class with `AU_INVARIANT(m_p != nullptr)`, unless the result goes to `erase()` at once.

**Fix:** use a function that it knows, or a range-based `for`. Or call it from a small trusted function. **Rule:** R32.

### exception

**Error in Strict.** Reported for `throw`, `try` and `catch`, and for the use of `std::exception` or a class that comes from it. Files outside Strict may use exceptions. In Strict nothing would show that a call can end the function. If exceptions are off, `throw` and `try` are already errors of the compiler. This example is built with `-fexceptions`:

```cpp
auto half(int n) -> int
{
  if (n < 0)
    throw 1; // refused: exception
  return n / 2;
}

auto half_or_nothing(int n) -> std::optional<int>
{
  if (n < 0)
    return std::nullopt;
  return n / 2;
}
```

**Fix:** return a `std::optional`, an enum, or a class that says what went wrong. Around code that throws, write a trusted function that catches everything, as below. **Rule:** R34.

### exception-border

**Error in Strict and in trusted code.** Reported once for each file in which an exception could leave a function halfway, past code that expects every call to come back. Some code in the binary of a standard library throws even in a file that is built without exceptions, such as `v.at(3)` with libstdc++, and another file of the program may catch it. There are two ways to stop the program at the border:

- **With exceptions**, as most old projects are built: every Strict and trusted function and lambda has to be `noexcept`. Then callbacks and virtual functions stop it too. Not needed are `main`, destructors, `consteval` functions, and what is `= default` or written by the compiler.
- **Without exceptions**, in a program where another file has them: the file needs `-fno-asynchronous-unwind-tables` as well. A `noexcept` does not help there, because only a caller that sees it stops at it. This is reported when the files are compared. In a build without optimization, the linker may take the file's copy of a function such as `std::stoi` for the old code too. Then the program also stops where old code would have caught something from it.

A program without exceptions in any file needs neither. Libraries that come as a binary are not seen: if one calls Strict code and catches what comes out, nothing is reported. This example is built with `-fexceptions`:

```cpp
auto third(const std::vector<int> &v) -> int // refused: exception-border
{
  return v.at(3);
}

auto third_or_stop(const std::vector<int> &v) noexcept -> int
{
  return v.at(3);
}

AU_TRUSTED("whatever is thrown ends here") auto size_of(int n) noexcept -> std::optional<int>
{
  try
  {
    return static_cast<int>(std::string(static_cast<std::size_t>(n), 'x').size());
  }
  catch (...)
  {
    return std::nullopt;
  }
}
```

**Fix:** build the whole program with `-fno-exceptions`, or do one of the two above. **Rule:** R34.

### lost-change

**Reported when** a copy is changed and nobody reads it. Most often a `&` is missing, and the original was meant. A copy is a parameter by value, or a variable that is copied from something that is still there. rustc refuses the most common form, because there a value moves instead.

```cpp
struct Item
{
  std::string name;
  int count = 0;
};

auto reset(std::vector<Item> &items) -> void
{
  for (auto item : items)
    item.count = 0; // refused: lost-change
}

auto reset_all(std::vector<Item> &items) -> void
{
  for (auto &item : items)
    item.count = 0;
}
```

**Not reported:** a type that may lead to something outside, such as a pointer, a view, or a class with a destructor of its own, and a call of a member function that somebody wrote, because it may do more than change the object.

**Fix:** take a reference. If the copy is meant, return or use it. If neither, remove the change.

### missing-case

**Reported when** a `switch` over an enum has no `default` and names not every value. For the others it does nothing, which is easy to miss when somebody adds a value. rustc refuses this too.

```cpp
enum class Light
{
  Red,
  Green,
  Off,
};

auto drives(Light l) -> bool
{
  switch (l) // refused: missing-case
  {
  case Light::Red:
    return false;
  case Light::Green:
    return true;
  }
  return false;
}
```

**Fix:** add a case for each value, with `break` where nothing is to be done. For an enum of a library, a `default` is fine as well. **Rule:** R24.

### narrowing

**Reported when** a number goes into a type by itself that may not hold it: a larger integer into a smaller one, or a floating-point number into an integer. The value then changes without a word. It comes from Clang, which knows some limits: `n & 0xff` fits into a `std::uint8_t`. A pragma does not turn it off.

**Not reported:** a signed number that becomes an unsigned one or the other way round, because correct code does that everywhere, `x += y` of two integers, and a `double` that becomes a `float`.

```cpp
auto length(const std::vector<int> &v) -> int
{
  return v.size(); // refused: narrowing
}

auto length_said(const std::vector<int> &v) -> int
{
  return static_cast<int>(v.size());
}
```

**Fix:** use the larger type. If the number is known to fit, or was checked, write `static_cast`. **Rule:** R23.

### switch-default

**Error in Strict.** Reported for a `default` in a `switch` over an enum of the project. With it, the compiler does not warn about a new value that was forgotten. It is not reported for numbers, or for enums of the system. [`not-compliant`](#not-compliant) counts it too.

```cpp
enum class Color
{
  Red,
  Green,
};

auto number(Color c) -> int
{
  switch (c)
  {
  case Color::Red:
    return 1;
  default: // refused: switch-default
    return 2;
  }
}

auto number_of_all(Color c) -> int
{
  switch (c)
  {
  case Color::Red:
    return 1;
  case Color::Green:
    return 2;
  }
  return 0;
}
```

**Fix:** list every value of the enum.

## Trusted code and other files

### unchecked-call

**Error in Strict.** Reported when Strict code uses a function, constructor, operator, destructor, class or lambda that comes from a Standard or Legacy file, or from a C library. It also covers a function that a function pointer is made from. `abort`, the maths functions of C, and harmless builtins of the compiler are accepted.

```cpp
// old.hpp
#pragma once
AU_PROFILE(legacy); // warned: not-checked
inline auto old(int n) -> int { return n; }

// a.cpp
#include "old.hpp"
AU_PROFILE(strict);
auto calls(int n) -> int
{
  return old(n); // refused: unchecked-call
}

auto mine(int n) -> int
{
  return n;
}

auto calls_mine(int n) -> int
{
  return mine(n);
}
```

**Fix:** make the other file Strict, or call it from a trusted function that says why it is right. **Rule:** R30.

### profile

**Error.** Reported when

- a file names a profile that does not exist, or two different ones
- Strict code declares a function that a Standard or Legacy file defines. This is also found in the comparison of files
- a function in a file of another profile overrides one from a Strict or Trusted file.

```cpp
AU_PROFILE(strickt); // refused: profile

// A file without a valid profile is Legacy.
auto one() -> int // warned: not-checked
{
  return 1;
}
```

**Fix:** make the other file Strict too, or leave this in a file of the same profile. **Rule:** R30.

### trusted-reason

**Error in every file.** Reported when a mark on a function has an empty reason,, or a mark on a file, class or global that needs one: `AU_TRUSTED("")`, `AU_PROFILE(trusted)`, `AU_NEEDS_TRUSTED("")`, `AU_SEND("")`, `AU_SYNC("")` or `AU_SORTABLE("")`. For `AU_UNSAFE` of Auxid, the reason is a comment that starts with `// SAFETY:` right above it.

```cpp
AU_TRUSTED("") auto no_reason(const int &x) -> int // refused: trusted-reason
{
  return *&x;
}

AU_TRUSTED("x is a reference, so its address is good") auto reason(const int &x) -> int
{
  return *&x;
}
```

The validator only looks if there is a text. It does not judge it. The reason of a trusted block, variable, member or class is only looked at in Strict files. **Fix:** say what makes the code safe, not what it does. **Rule:** R31.

### needs-trusted

**Error in Strict.** Reported when Strict code, outside trusted code, calls a function with `AU_NEEDS_TRUSTED` or takes its address. It is also reported if a function of the library, or another template, would call such a constructor with what it is given.

```cpp
AU_NEEDS_TRUSTED("i is below 4") AU_TRUSTED("the caller promises it") auto at(const int *p, std::size_t i) -> int
{
  return p[i];
}

auto calls(const std::array<int, 4> &a) -> int
{
  return at(a.data(), 1); // refused: needs-trusted
}

auto promises(const std::array<int, 4> &a) -> int
{
  AU_TRUSTED("1 is below 4")
  {
    return at(a.data(), 1);
  }
}
```

**Fix:** call a checked function instead, such as `operator[]`. **Rule:** R31.

### missing-mark

**Warning about trusted code** that Strict code can call with something wrong. It looks at functions in Trusted files and at functions marked `AU_TRUSTED`, if other files can call them or Strict code does. Reported for

- a raw pointer parameter that is read without a comparison with null, used as an array, passed to a library, or kept in a member
- a number that leads to a place in raw memory, and is never compared with anything
- a public member that trusted code uses to find a place in raw memory.

Any comparison counts as a check, also a wrong one. `AU_REQUIRES` and `AU_ASSERT` do not count, because a normal build does not check them.

```cpp
AU_TRUSTED("p is good") auto reads(const int *p) -> int // warned: missing-mark
{
  return *p;
}

AU_TRUSTED("null is checked") auto looks_first(const int *p) -> int
{
  return p == nullptr ? 0 : *p;
}

AU_NEEDS_TRUSTED("p is not null") AU_TRUSTED("the caller promises it") auto marked(const int *p) -> int
{
  return *p;
}
```

**Fix:** take a reference or a `std::span`. Or write `AU_NULL_TERMINATED` or `AU_NEEDS_TRUSTED`. It belongs to the assumption [A1](rules.md#1-what-is-promised).

### spec

**Error in Strict.** The last two are also reported in other files, and there `AU_PROVEN` is an error too. Reported when a condition or mark is used in a wrong way:

- `AU_REQUIRES`, `AU_ENSURES`, `AU_EXAMPLE` and `AU_PROVEN` have to be the first statements of a function
- `AU_ASSERT` has to be a statement of its own
- a condition may not change anything
- `AU_ENSURES` needs a function that returns a value
- a destructor cannot have `AU_NEEDS_TRUSTED`
- the second argument of `AU_SEND` and `AU_SYNC` has to be `send`, `sync` or `any`.

```cpp
auto late(int n) -> int
{
  const int half = n / 2;
  AU_REQUIRES(n > 0); // refused: spec
  return half;
}

auto early(int n) -> int
{
  AU_REQUIRES(n > 0);
  return n / 2;
}
```

**Fix:** move the statement to the top, or remove the side effect.

### hidden-code

**Error.** The validator must see the same code as the compiler. Reported when

- a file uses `__auxid_validator__`, except in an `#if`, `#ifdef` or `#ifndef` around the definitions of macros that start with `AU_`. Every other line inside such a block is reported
- Strict code names something in `au::validator` outside an `AU_` macro
- a Strict file, after the preprocessor, is different for the compiler and the validator. Only what `AU_` macros stand for may differ. For this, the validator reads the file twice.

```cpp
#define AU_FINE 1

#define CHECKED defined(__auxid_validator__) // refused: hidden-code

auto size() -> int
{
  return AU_FINE;
}
```

**Fix:** do not use `__auxid_validator__`. **Rule:** R35.

## Globals

A global is a variable outside functions, a `static` member, or a `static` or `thread_local` variable in a function. All of these are errors. They belong to R28.

### mutable-global

**Error in Strict.** Reported when Strict code uses a global that is not `const`, or declares a `static` or `thread_local` variable in a function that is not. Writing to `std::cout`, `std::cerr` and `std::clog` is fine.

```cpp
int g_count = 0;
constexpr int LIMIT = 10;

auto counted() -> int
{
  return g_count; // refused: mutable-global
}

auto limit() -> int
{
  return LIMIT;
}
```

**Fix:** pass it as a parameter, or make it `constexpr`.

### init-order

**Error, from the comparison of files.** Reported when Strict code reads a global whose first value is only computed when the program starts. Another global may read it before that. It is found if the definition is in the same file, or in another file of the run. A global that is itself marked `AU_TRUSTED` is left out.

```cpp
// a.cpp
extern const std::size_t limit;
auto reads() -> std::size_t
{
  return limit; // refused: init-order
}

// b.cpp
AU_PROFILE(trusted, "an example");
static auto compute() -> std::size_t
{
  return std::string("abc").size();
}
extern const std::size_t limit = compute();
```

**Fix:** make the global `constexpr` or `constinit`, or create it inside a function.

### unchecked-global

**Error, from the comparison of files.** Reported when Strict code reads a global that a Standard or Legacy file declares, and whose value is not visible.

```cpp
// old.hpp
#pragma once
AU_PROFILE(legacy); // warned: not-checked
extern const int old_limit;
constexpr int VISIBLE = 3;

// a.cpp
#include "old.hpp"
AU_PROFILE(strict);
auto reads() -> int
{
  return old_limit; // refused: unchecked-global
}

auto reads_visible() -> int
{
  return VISIBLE;
}
```

**Fix:** declare it in a Strict file, or pass the value as a parameter.

### destroyed-global

**Error, from the comparison of files.** Globals are destroyed when the program ends. Reported when the destructor of one may read another one that is already gone, or calls something that is only known when the program runs, such as a function pointer. Calls are followed through all files, but not into trusted code. A global that is defined earlier in the same file is fine, because it is destroyed later.

```cpp
struct Log
{
  Log() = default;
  Log(const Log &) = delete;
  auto operator=(const Log &) -> Log & = delete;
  ~Log();
};

constinit const Log trace{};
constinit const std::string name{"abc"};

Log::~Log()
{
  if (name.empty()) // refused: destroyed-global
    return;
}
```

**Fix:** do not read the global in a destructor. Or define it earlier in the same file, or make it `constexpr`.

## Threads

[validator.md](validator.md#threads) explains the marks. Both are errors in Strict, and belong to R29. The functions of a class that are defined in another file are looked at in the comparison of files.

### not-send

**Reported when** something goes to another thread that is not safe to use there. A parameter with `AU_NEEDS_SEND` says that its argument goes to a thread. If a trusted function starts a thread itself and has no such marks, all of its arguments count. It sees `std::thread`, `std::jthread`, `std::async`, `pthread_create`, `thrd_create`, `CreateThread`, `_beginthread` and `dispatch_async`.

Not send are

- pointers that allow writing, and `void *`
- `shared_ptr` and `weak_ptr` of something that is not `const`
- unions, `std::function`, and types of the library that the validator does not know
- a class with trusted code in it, or from a Standard or Legacy file, without `AU_SEND`
- a reference or `unique_ptr` to a class that others can derive from, without the mark. With it, every derived class has to keep it.

```cpp
template <typename F> AU_TRUSTED("stands for a thread") auto on_thread(AU_NEEDS_SEND F AU_IN(static) f) -> void
{
  f();
}

auto shares() -> void
{
  const auto n = std::make_shared<int>(1);
  on_thread([n]() -> void {}); // refused: not-send
}

auto owns() -> void
{
  on_thread([n = std::string("abc")]() -> void {});
}
```

**Fix:** give the thread its own value, or an `Arc`. Write `AU_SEND("reason")` on a class with trusted code, if it is true.

### not-sync

**Reported when** several threads would use something at the same time that is not safe for that. A parameter with `AU_NEEDS_SYNC` says so. What is not send for the reasons above is mostly not sync either. A lambda that captures something by reference that is not `const` is not sync, and neither is a class with a `mutable` member.

```cpp
template <typename F> AU_TRUSTED("stands for many threads") auto on_all(AU_NEEDS_SYNC const F &f) -> void
{
  f();
}

auto shares() -> void
{
  int n = 0;
  on_all([&n]() -> void { static_cast<void>(n); }); // refused: not-sync
}

auto shares_const() -> void
{
  const int n = 0;
  on_all([&n]() -> void { static_cast<void>(n); });
}
```

It is also reported for a `const` global or `static` in a Strict file whose type is not sync, for example a `Cell`. Every thread can use it, although nothing hands it to one.

**Fix:** put it in a `Mutex`, or make it `const`. A type of your own with trusted code needs `AU_SYNC("reason")`, if it is true.

## Build flags

Strict relies on checks in the program itself. So the program has to be built with these flags, and the validator has to see them:

```sh
-fsanitize=signed-integer-overflow,integer-divide-by-zero,shift-exponent,float-cast-overflow,array-bounds
-fsanitize-trap=signed-integer-overflow,integer-divide-by-zero,shift-exponent,float-cast-overflow,array-bounds
-fno-finite-loops
-fstack-clash-protection   # only on Linux
-Wframe-larger-than=16384 -Werror=frame-larger-than   # only on macOS
-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST   # libc++. Others: see unhardened
```

The first four reports below come once per file, at the first place that needs the flag. They are also given for files under `--believe`, for the flags that the project itself has.

### unchecked-arithmetic

**Error in Strict.** Reported when a flag is missing and the code has something that needs it:

| Code | Check |
|------|-------|
| `+`, `-`, `*`, `++`, `--` of signed numbers, and `abs` | `signed-integer-overflow` |
| `/` and `%` of integers | `integer-divide-by-zero`, and `signed-integer-overflow` for `INT_MIN / -1` |
| `<<` and `>>` | `shift-exponent` |
| A floating-point number that becomes an integer | `float-cast-overflow` |
| A variable index into an array | `array-bounds` |

- Not reported: unsigned `+`, `-` and `*`, and an operation whose constants show that it is fine, such as `n / 7`.
- The check has to stop the program. So `-fsanitize-recover`, a list of exceptions, or `-fsanitize-skip-hot-cutoff` is not enough.
- `-fwrapv` is enough for overflow, but not for `INT_MIN / -1`.
- `-ffast-math` and `-ffinite-math-only` are refused if the code uses floating-point numbers.
- Functions of the library outside the model are followed into their code.

This example is built without the first two flags:

```cpp
auto next(int n) -> int
{
  return n + 1; // refused: unchecked-arithmetic
}

auto next_unsigned(unsigned n) -> unsigned
{
  return n + 1;
}
```

**Fix:** add the flags of the message to the build of the program. **Rule:** R23. More is in [validator.md](validator.md#arithmetic).

### finite-loops

**Error in Strict.** Reported when a file has a `while`, `do` or `for`, or a call that may be a recursion, and is built without `-fno-finite-loops`. C++ lets the compiler assume that loops end, and remove one that does not. A range-based `for` alone does not need the flag. This example is built without it:

```cpp
auto sum(const std::vector<unsigned> &v) -> unsigned
{
  unsigned n = 0;
  for (const unsigned x : v)
    n += x;
  while (n > 100) // refused: finite-loops
    n /= 2;
  return n;
}
```

**Fix:** build the program, and what the validator reads, with `-fno-finite-loops`. **Rule:** R23.

### stack-probes

**Error in Strict, on Linux and macOS.** Reported when a file with Strict functions is built without `-fstack-clash-protection`, or on macOS without a limit for the size of a frame. Below each stack is a guard page, at which a program stops that runs out of stack. A function with variables larger than that page can skip it, and then changes the variables of another thread. With the flag, every page is touched in order. rustc always does this.

**On macOS**, Clang ignores that flag. There, the compiler has to refuse a function whose frame is larger than the guard page: `-Wframe-larger-than=16384 -Werror=frame-larger-than`, or 4096 on Intel. Keep a large buffer in a `std::vector` or an `au::Vec`, not in a variable. Sanitizers make frames larger, so leave the limit out of those builds. With link time optimization, the limit is only known when linking, and this is not checked.

**Fix:** build the program, and what the validator reads, with `-fstack-clash-protection`, or with the limit on macOS. **Rule:** R23.

### unhardened

**Error in Strict.** Reported when the code relies on a check of the standard library, such as `v[i]`, `front()` or `*` of an `optional`, and the library is built without its checks. This example is built without the flag:

```cpp
auto first(const std::vector<int> &v) -> int
{
  return v[0]; // refused: unhardened
}

auto first_of_all(const std::vector<int> &v) -> int
{
  for (const int x : v)
    return x;
  return 0;
}
```

**Fix:** add the flag for your library: `-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST` or a stricter mode, `-D_GLIBCXX_ASSERTIONS`, or `-D_MSVC_STL_HARDENING=1`. **Rules:** A3, R20.

### build-mismatch

**Error, from the comparison of files.** Reported when a file is built without checks that a Strict file of the same program needs. The linker keeps one copy of an inline function, and may keep the one without checks. It compares the five checks of arithmetic, `-ffast-math`, `-fno-finite-loops` and `-fstack-clash-protection`, but not the hardening of the library.

**Example:** `a.cpp` is Strict and built with all flags. `b.cpp` is Trusted, belongs to the same program, and is built without `-fsanitize`. The report is at `b.cpp`.

**Fix:** build every file of the program with the same flags. **Rule:** R36.

## Several files, templates and modules

All files of one run are compared with each other. If the project is built with Ninja, only files of the same program or library are. See [validator.md](validator.md#several-files).

### link-mismatch

**Error, from the comparison of files.** Reported when two files disagree about a function, global or class that they share, and at least one of them is Strict or Trusted: about its type, its members, its lifetimes, its thread marks, or the code of something in a header.

```cpp
// a.cpp
enum class Color
{
  Red,
  Green,
};
auto first() -> int { return static_cast<int>(Color::Red); }

// b.cpp
enum class Color // refused: link-mismatch
{
  Green,
  Red,
};
auto second() -> int { return static_cast<int>(Color::Red); }
```

The report is at one of the two files, and a note names the other. **Fix:** keep one declaration in a header, and include it in both files. **Rule:** R36.

### not-linked

**Warning, or error with `--compliance=error`.** Reported when Strict code uses a function or global that no file of the run defines. Then nobody has checked the definition.

```cpp
// a.cpp
auto elsewhere() -> int;
auto here() -> int
{
  return 1;
}
auto calls() -> int
{
  return elsewhere() + here(); // warned: not-linked
}
```

**Fix:** give the validator all files of the program in one run. **Rule:** R35.

### not-instantiated

**Warning.** Reported for a template in a Strict file that no file of the run uses. A template is only checked for the types that it is used with.

```cpp
template <typename T> auto unused(T x) -> T // warned: not-instantiated
{
  return x;
}

template <typename T> auto used(T x) -> T
{
  return x;
}

auto uses() -> int
{
  return used(1);
}
```

**Fix:** use it in a test that the validator reads. **Rule:** R35.

### module

**Error in every file.** Reported when a compiled C++ module that is imported

- is older than its source
- was compiled without `__auxid_validator__`, so its lifetimes are gone
- was compiled by a Clang whose builtin functions have other numbers.

The report is at the first line of the file with the `import`. With `-p`, the validator compiles such a module itself, if `compile_commands.json` has its source. Then nothing is reported. **Fix:** give the validator the build directory with `-p`. **Rule:** R35. More is in [validator.md](validator.md#projects-with-modules).

## Files that were not checked

### not-checked

**Warning, or error with `--compliance=error`.** Reported once for each Standard or Legacy file of the project, because it was not borrow checked. It counts and lists the borrows in it that still need a lifetime. It is reported even with `--compliance=off`.

```cpp
AU_PROFILE(legacy); // warned: not-checked
auto one() -> int
{
  return 1;
}
```

**Fix:** write `AU_PROFILE(strict);`, and fix what is found then. [migrate.md](migrate.md) helps. **Rule:** R35.

### not-compliant

**Warning, or error with `--compliance=error`. Off with `--compliance=off`.** Reported once for each file that breaks a part of the Rigid C++ contract that is not about borrows. The notes list the places:

- a function without a trailing return type. Constructors, destructors, conversions, lambdas, defaulted functions and `extern "C"` are left out
- the global `new` or `delete`. Placement `new` and the operators of a class are left out
- `dynamic_cast`, `typeid`, or a build with RTTI on
- `#include <iostream>`
- in Strict, a `default` in a `switch` over an enum of the project (also [`switch-default`](#switch-default)).

It applies to every profile, and to trusted code.

```cpp
int old_style() // warned: not-compliant
{
  return 1;
}

auto new_style() -> int
{
  return 1;
}
```

**Fix:** change the places in the notes, and build with `-fno-rtti`.

## Advice

These are warnings about code that can be safe and still wrong. They can be mistaken. No report here does not mean that the code does what you want.

### likely-bug

**Warning in every file.** It comes from Clang, and the text names the check. There are two sources.

**Always: checks of clang-tidy.** These 51 are used. All names start with `bugprone-`, except the last two.

| Check | Finds |
|-------|-------|
| `assert-side-effect` | An `assert` whose condition changes something |
| `casting-through-void` | A cast from one pointer type to another by way of `void *` |
| `chained-comparison` | `a < b < c` |
| `copy-constructor-init` | A copy constructor that does not copy its base class |
| `copy-constructor-mutates-argument` | A copy that changes the original |
| `dynamic-static-initializers` | A `static` variable in a header whose first value is computed when the program runs |
| `float-loop-counter` | A loop that counts with a floating-point number |
| `fold-init-type` | `std::accumulate` and similar with a start value of a type that loses something |
| `forwarding-reference-overload` | A constructor with `T &&` that hides the copy or move constructor |
| `inaccurate-erase` | `erase(remove(...))` without the second `end()` |
| `incorrect-roundings` | Rounding by adding 0.5 and casting to an integer |
| `infinite-loop` | A loop whose condition nothing in it changes |
| `integer-division` | An integer division whose result is used as a floating-point number |
| `invalid-enum-default-initialization` | An enum that starts as 0, although it has no such value |
| `misplaced-pointer-arithmetic-in-alloc` | `malloc(n) + 1` where `malloc(n + 1)` was probably meant |
| `missing-end-comparison` | The iterator of an algorithm used as a `bool`, without a comparison with `end()` |
| `move-forwarding-reference` | `std::move` where `std::forward` belongs |
| `multi-level-implicit-pointer-conversion` | A pointer to a pointer that becomes a `void *` by itself |
| `nondeterministic-pointer-iteration-order` | A loop over a set of pointers, or a sort of them, whose order differs from run to run |
| `non-zero-enum-to-bool-conversion` | An enum without a value 0 used as a `bool` |
| `optional-value-conversion` | An `optional` that is opened and then wrapped into one again |
| `parent-virtual-call` | A call of a grandparent's virtual function that skips the parent |
| `raw-memory-call-on-non-trivial-type` | `memset`, `memcpy` or `memcmp` on objects that do not allow it |
| `redundant-branch-condition` | An inner `if` that asks the same as the outer one |
| `shared-ptr-array-mismatch` | A `shared_ptr<T>` of a `new T[n]` |
| `signed-char-misuse` | A `signed char` that becomes a larger number, and may be negative |
| `sizeof-container` | `sizeof` of a container, where its size was probably meant |
| `sizeof-expression` | Other suspicious uses of `sizeof` |
| `spuriously-wake-up-functions` | A wait for a condition variable that is not in a loop |
| `standalone-empty` | `v.empty();` where `v.clear();` was probably meant |
| `string-constructor` | `std::string('x', 50)`, and other wrong arguments |
| `string-integer-assignment` | A number assigned to a string, which becomes one character |
| `string-literal-with-embedded-nul` | A `'\0'` inside a literal, where the text ends too early |
| `stringview-nullptr` | A `string_view` made from `nullptr` |
| `suspicious-enum-usage` | Enums joined with <code>&#124;</code> that are probably no bit flags |
| `suspicious-memory-comparison` | `memcmp` of objects with unused bytes or several forms of one value |
| `suspicious-memset-usage` | `memset` with a value or size that is probably wrong |
| `suspicious-missing-comma` | Two string literals in a list with no comma between them |
| `suspicious-realloc-usage` | `p = realloc(p, n)`, which loses the memory if it fails |
| `suspicious-semicolon` | `if (x);` |
| `suspicious-string-compare` | The result of `strcmp` used as a `bool` or compared with an odd number |
| `swapped-arguments` | Arguments that seem to be swapped, by their conversions |
| `tagged-union-member-count` | A union with a tag whose enum has more or fewer values than the union has members |
| `terminating-continue` | `continue` in a `do ... while (false)` |
| `too-small-loop-variable` | A loop counter whose type is smaller than its limit |
| `undelegated-constructor` | A constructor that makes a temporary where it probably meant to call another constructor |
| `unhandled-self-assignment` | An `operator=` that is wrong for `a = a` |
| `unique-ptr-array-mismatch` | A `unique_ptr<T>` of a `new T[n]` |
| `virtual-near-miss` | A function that almost overrides a virtual one, apart from a small typing mistake |
| `misc-redundant-expression` | `a == a`, `a && a`, and conditions that are always the same |
| `readability-suspicious-call-argument` | Arguments that seem to be swapped, by their names |

**With `--hints`: more from Clang.** It also runs the static analyzer of Clang (without its checks for dead code, leaks and unsafe C functions) and the warnings `-Wlifetime-safety`, `-Wdangling`, `-Wreturn-stack-address`, `-Wuninitialized` and `-Wsometimes-uninitialized`. A line that already has an error is left out. It takes several times longer. See [validator.md](validator.md#bugs-that-clang-finds-with-more-time).

```cpp
auto between(int a, int b, int c) -> bool
{
  return a < b < c; // warned: likely-bug
}

auto really_between(int a, int b, int c) -> bool
{
  return a < b && b < c;
}
```

**Fix:** ask what the code should do. If it is right, write it in a clearer way. `[[clang::suppress]]` on the statement only silences the static analyzer of `--hints`, whose names have a dot, such as `core.DivideZero`. A `// NOLINT` comment at the end of the line silences the checks of clang-tidy.

### lost-flag

**Warning in Strict.** Reported when a local `bool` starts as `false`, is set to `true`, and the function or the round of the loop is then certain to leave before anyone reads it. It only follows conditions that are already decided at that point, and gives up after 20,000 steps. A flag that a lambda captures, or whose address is taken, is left out.

```cpp
auto words(std::string_view text) -> int
{
  bool bad = false;
  int count = 0;
  for (const char c : text)
  {
    if (c == '/')
    {
      bad = true; // warned: lost-flag
      break;
    }
    ++count;
  }
  if (count == 0)
    return 0;
  return bad ? -1 : count;
}

auto words_or_error(std::string_view text) -> int
{
  bool bad = false;
  int count = 0;
  for (const char c : text)
  {
    if (c == '/')
    {
      bad = true;
      break;
    }
    ++count;
  }
  if (bad)
    return -1;
  return count;
}
```

**Fix:** look at the flag before the other condition, or return where it is set.

### recursion

**Warning in Strict.** A function that calls itself, also by way of others, uses up the stack if the input is long. **Reported when** nothing shows a limit. As a limit counts

- a parameter or member that each call counts up or down, and that is compared with a constant from 3 to 10,000. The comparison has to be on the way of the recursion, and end it: it leaves the function, gives the result, or is around the call. Another function that compares the same member does not count. For a larger constant, the text says that the limit is too high. 10,000 is for a stack of 8 MB. With `--stack=24K`, or `stack = "24K"` under `[validate]` in `auxid.toml`, the most is one call for each 800 bytes. That is a guess, because the validator does not know how much the compiler takes
- the same with a member or parameter instead of the constant, if the names of both have `depth`, `deep`, `nest` or `recurs` in them, as in `if (deep >= m_deepest) return fail(...)`, and the function does not change the limit. The validator cannot see how large it is, so try the largest one. With `--stack`, only a constant counts
- an argument that is a fraction of the problem, such as `n / 2` or half of a span.

Also reported is a class that owns exactly one more of its own type, such as a list node with a `unique_ptr` to the next one. Destroying a long list is a recursion too. A destructor of your own that takes the list apart is accepted. A class with two or more such members is a tree, and is not reported.

It only sees calls inside one file and what it includes, by name or to a virtual function, and not calls through pointers. Trusted functions are left out.

```cpp
auto count_down(unsigned n) -> unsigned
{
  return n == 0 ? 0 : count_down(n - 1); // warned: recursion
}

constexpr int MOST = 100;

auto limited(unsigned n, int depth) -> unsigned
{
  if (depth > MOST)
    return 0;
  return n == 0 ? 0 : limited(n - 1, depth + 1);
}

struct Node
{
  int value = 0;
  std::unique_ptr<Node> next; // warned: recursion
};
```

**Fix:** pass on a depth and return an error above a constant. Or use a loop with a container for what is still to do.

### signed-digits

**Warning in Strict.** Reported when the result of Auxid's `parse_int` with a signed type is only checked for being below 0. The text `-0` gets through, because it is 0. It is not reported if 0 is refused too, or if the function looks at the text itself. The example leaves out the include of Auxid:

```cpp
auto age(std::string_view text) -> bool
{
  const auto n = au::parse_int<long>(text);
  return n && *n >= 0; // warned: signed-digits
}

auto age_of_digits(std::string_view text) -> bool
{
  return au::parse_digits<long>(text).has_value();
}
```

**Fix:** use `parse_digits` if the text may only have digits. If `-0` is fine, leave it.

### mixed-range

**Warning in Strict.** Several nested calls of one function share a list. **Reported when** a function that calls itself keeps `list.size()` as the start of its own part, then adds to the list in a loop that can call the function again, and then uses that start. What the nested calls added is in between. It is not reported if the function makes the list shorter again, such as with `resize` or `pop_back`.

```cpp
struct State
{
  std::vector<std::size_t> args;
  std::vector<std::size_t> starts;
  std::size_t left = 0;
};

constexpr int DEEPEST = 100;

auto mixed(State &state, int depth) -> std::size_t
{
  if (depth > DEEPEST)
    return 0;
  const std::size_t start = state.args.size(); // warned: mixed-range
  while (state.left > 0)
  {
    --state.left;
    const std::size_t child = mixed(state, depth + 1);
    state.args.push_back(child);
  }
  state.starts.push_back(start);
  return state.starts.size();
}
```

**Fix:** collect what belongs together in a list of its own, and add it to the shared one after the loop.

### silenced

**Warning, only with `--since=COMMIT`.** It compares the text of the project with a git commit, and reports changes that make the validator check less:

- **New:** `AU_TRUSTED`, `AU_UNSAFE`, `AU_SEND`, `AU_SYNC`, `AU_SORTABLE`, `AU_IN(static)`, an `AU_PROFILE` that is not `strict`, `--compliance=off`, `-fsanitize-recover`, `-fno-sanitize`, `-ffinite-loops`, `-fno-stack-clash-protection`, `-ffast-math` and `-ffinite-math-only`
- **Gone or changed:** other `AU_` marks and conditions, `AU_PROFILE(strict)`, and flags for sanitizers and hardening, `-fno-finite-loops` and `-fstack-clash-protection`

Code that only moved is not reported. **Example:** a commit adds `AU_TRUSTED("faster")` before a function. With `--since=main`, the report says `new since main: AU_TRUSTED("faster")`.

**Fix:** undo it and fix the code. If it is needed, tell the people who review it why.

## Reports from running code

These only come if you ask for them. They only see the calls that are made, so they find mistakes but prove nothing. [validator.md](validator.md#runtime-checks) explains the options.

### runtime

**Error** when a condition is false: `AU_REQUIRES`, `AU_ENSURES`, `AU_EXAMPLE`, `AU_INVARIANT` or `AU_ASSERT`.

- With `--sanitize`, `--failures=N` or `--orders=N`: while the tests of the project run.
- With `--inputs=N`: for inputs that the validator makes up. Clang evaluates the functions, and nothing really runs. Undefined behavior that it meets there is also reported here. `--sanitize` does this too, with 200 inputs.

**Warning**, only with these options that build the program:

- an `AU_NEEDS_TRUSTED` without an `AU_REQUIRES` that could check it, unless the function takes a pointer
- an `AU_ENSURES` or `AU_INVARIANT` that cannot be checked in this function. The text says why.

This example is checked with `--inputs=200`:

```cpp
auto half(int x) -> int
{
  AU_REQUIRES(x >= 0);
  AU_ENSURES(r, r * 2 == x); // refused: runtime
  return x / 2;
}

auto rounded_half(int x) -> int
{
  AU_REQUIRES(x >= 0);
  AU_ENSURES(r, r <= x);
  return x / 2;
}
```

**Fix:** for `AU_REQUIRES`, fix the caller that the note names. For the others, fix the function. Only change the condition if it is wrong.

### missing-goal

**Warning in Strict, with `--inputs=N`.** Reported once for each file, with the functions that have no `AU_ENSURES` and no `AU_EXAMPLE`, although `--inputs` could try them. Only those are named that contain a decision or a loop, and of those that no other file can call, only the ones with a loop. Left out are templates, trusted functions, operators, private members, `main`, functions without a result, and those that another condition uses.

```cpp
auto count(std::span<const int> all, int x) -> int // warned: missing-goal
{
  int n = 0;
  for (const int y : all)
    n += y == x ? 1 : 0;
  return n;
}
```

**Fix:** say what the result should be, with a condition or an example from the task, and not from the code. If the project has other tests for that, `--goals=off` or `goals = "off"` under `[validate]` in `auxid.toml` turns this warning off for the whole project.

### weak-goal

**Warning in Strict, with `--inputs=N`.** The validator changes the results of a function: one more, one less, 0, the opposite `bool`, or a list or text that is empty or has one item less. If three of four wrong results of the same kind get past all `AU_ENSURES` of the function, it says so. Not for functions with an `AU_EXAMPLE`.

```cpp
auto after(int x) -> int
{
  AU_REQUIRES(x < 1000);
  AU_ENSURES(r, r > x); // warned: weak-goal
  return x + 1;
}

auto percent(int x) -> int
{
  AU_ENSURES(r, r >= 0 && r <= 100);
  AU_EXAMPLE(percent(5) == 5);
  return x < 0 ? 0 : x > 100 ? 100 : x;
}
```

**Fix:** say what the result is, and not only what is true of it. Comparing with a slow and simple definition is best. If several results are right, add an `AU_EXAMPLE`.

### sanitizer

**Error, with `--sanitize`, `--failures=N` or `--orders=N`.** Reported when

- a sanitizer of Clang finds wrong memory use, undefined behavior or a data race while the tests run. Data races need `--sanitize=thread` or `--orders`
- a test fails for another reason, or the project has no tests
- with `--orders`, a test fails when threads run in another order.

**Warning** when the tests do not end after a call was made to fail (`--failures`), or in another order of threads (`--orders`).

This passes the check alone, and is found with `--sanitize`:

```cpp
AU_TRUSTED("wrong on purpose") auto freed() -> int
{
  auto p = std::make_unique<int>(1);
  const int *q = p.get();
  p.reset();
  return *q; // found with --sanitize
}
```

**Fix:** it is a real mistake, most often in trusted code. Start with the first place that the report names.

## Lean proofs

`AU_PROVEN` asks for a proof in Lean that a function keeps its `AU_ENSURES`. The last three reports are printed as text, and are not in the `diagnostics` of `--json`.

### not-translatable

**Error, with `emit-lean` and `prove`.** Reported when a function with `AU_PROVEN`, or one that it calls, uses something that cannot be translated to Lean yet. Among these are

- parameters or results that are not numbers, `bool` or plain structs: floating-point numbers, references that can change something, classes of the library
- methods, templates, recursion, trusted blocks, and functions without a visible body
- assignments and `++` inside a larger expression
- a range-based `for`, a loop or `if` that declares a variable in its condition, and `break` in the middle of a `case`.

```cpp
auto positive(double x) -> bool // refused: not-translatable
{
  AU_PROVEN;
  return x > 1.0;
}

auto small(int x) -> bool
{
  AU_PROVEN;
  return x < 10;
}
```

**Fix:** use simpler code in the proven function, or move this part out of it.

### lean-stale

**Error, with `emit-lean --verify`.** The generated Lean file is missing, or is not what the validator would write for the code now. **Fix:** run `auxid-validator emit-lean`.

### lean-setup

**Error, with `prove`.** Lean could not read the file that the validator generated, so nothing was proven. This is not a mistake in your code. **Fix:** install the version in `lean-toolchain` with `elan toolchain install`.

### unproven

**Error, with `prove`.** A function with `AU_PROVEN` has no proof that holds: it is missing and Lean found none by itself, it is for another statement, it uses `sorry` or another axiom, or one of the two proof checkers refuses it. [validator.md](validator.md#how-proofs-are-checked) lists all conditions. If the function does something else than it promises, the report names values that show it. **Fix:** repair the function, or write or repair the proof in the `.proof.lean` file.

## The AU_ macros

They come from [validator.hpp](../include/auxid/validator.hpp). In a normal build, they do nothing.

| Macro | Says | Is it checked? |
|-------|------|----------------|
| `AU_PROFILE(strict)` | The profile of this file: `strict`, `standard`, `legacy`, or `trusted` with a reason | [`profile`](#profile) |
| `AU_LIFETIME(a)` | This class holds borrows with the lifetime `a` | In Strict |
| `AU_IN(a)` | This type borrows with the lifetime `a`. `self` is the object, `static` is the whole program | In Strict. Believed in trusted code |
| `AU_TRUSTED("reason")` | This function, block, variable, member or class is not checked | Only that there is a reason |
| `AU_NEEDS_TRUSTED("promise")` | Only trusted code may call this function | [`needs-trusted`](#needs-trusted) |
| `AU_NULL_TERMINATED` | This text ends in `'\0'` | [`raw-pointer`](#raw-pointer) |
| `AU_SEND("reason")`, `AU_SYNC("reason")` | This class may go to another thread, or be used by several. A second argument, `send`, `sync` or `any`, says what its type arguments need | Believed |
| `AU_NEEDS_SEND`, `AU_NEEDS_SYNC` | This parameter goes to another thread, or to several. On a function, its object does | [`not-send`](#not-send), [`not-sync`](#not-sync) |
| `AU_CALLED_LATER` | This function is called later, by code that only sees its types | [`annotation-mismatch`](#annotation-mismatch) |
| `AU_SORTABLE("reason")` | `==` and `<` of this class agree, and a copy has the same value | Believed |
| `AU_REQUIRES(condition)` | What a function needs | When the program runs with `RIGID_RUNTIME_VALIDATION`, with `--inputs` and `--sanitize`, and in proofs |
| `AU_ENSURES(result, condition)` | What is true of the result | With `--inputs` and `--sanitize`, and in proofs |
| `AU_EXAMPLE(f(2) == 4)` | One result, from the task | With `--inputs` and `--sanitize` |
| `AU_INVARIANT(condition)` | What is true of every object between calls | With `--inputs` and `--sanitize`. In the form `m_p != nullptr`, always in Strict ([`maybe-empty`](#maybe-empty)) |
| `AU_ASSERT(condition)` | What is true here | Like `AU_REQUIRES` |
| `AU_PROVEN` | There must be a proof in Lean. For simple arithmetic, it is [found automatically](validator.md#proofs-without-writing-them) | With `prove` |
| `AU_TRIED_OUT`, `AU_TRIED_OUT_ALIVE(x)` | For containers: whether `--inputs` is evaluating the function now, and whether a member of a union is alive | |

If `RIGID_RUNTIME_VALIDATION` is defined, a false `AU_REQUIRES` or `AU_ASSERT` calls `AU_VALIDATOR_PANIC(message)`, which you can define yourself. `AU_UNSAFE` belongs to Auxid. It is like `AU_TRUSTED`, with its reason in a `// SAFETY:` comment.

## What is only believed

The validator takes these as true. If one is not, a program without any report can still have undefined behavior.

- **Trusted code is right**: functions, blocks, variables and files with `AU_TRUSTED` or `AU_UNSAFE`, and the reasons in them. [`missing-mark`](#missing-mark) and `--hints` only find some mistakes. `auxid-validator report` lists every such place.
- **`AU_SEND`, `AU_SYNC` and `AU_SORTABLE` are true.**
- **Trusted functions keep their lifetimes and marks**, such as an `AU_IN` or an `AU_NULL_TERMINATED` on their result.
- **`AU_REQUIRES` and `AU_ASSERT` are not relied on.** They are not checked in a normal build, so the validator learns nothing from them.
- **The standard library is right**, and does what [the model](../src/validator/rules/Library.lean) in the validator says. That model is written by hand. The rows for member functions are tried with AddressSanitizer.
- **Files under `--believe` were checked** in a run of their own. Here, only their flags and hidden borrows are looked at.
- **The program is built with the flags that the validator saw.**
- **All files of the program were in the run.** What no file defines gets [`not-linked`](#not-linked), and C files are not read.
- **Clang and the hardware are right.**

Not looked at in any way: deadlocks, running out of memory, and whether the program does what you want. [rules.md](rules.md#1-what-is-promised) and [What is missing](validator.md#what-is-missing) say more.
