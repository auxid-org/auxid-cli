# For AI agents

This is C++20 with [Auxid](libauxid/README.md). Every file is Strict: `auxid validate` proves nothing about what the program should do, but it refuses code that could use memory wrongly. The compiler accepts much more than that, so a build that works is not enough.

## Before you write code

Write down what the program should do as cases, in `tests/cases/`. `auxid test` runs the program on each and compares:

```
=== refuses a word
--- in
1
two
--- out
line 2: not a number
--- exit 1
```

- Write them from the task, at least one for each sentence of it, and work out by hand what is expected. Do that before the code, and never copy what the program prints.
- Add what the task does not show: no input, an empty line, a tab, `\r`, `-0`, the largest number and one more, a mistake in the first, a middle and the last place, a very long line.
- Do not judge output by reading it. If you try something, make it a case.
- `--- in escaped` knows `\t`, `\r`, `\\`, `\xHH` and `\{+1*50000}` for a text many times, and a `\` at the end of a line means no line break. There are also `--- args`, `--- file <name>` and `--- err`. `auxid help cases` says more.

## After each change

```bash
auxid validate --agent
```

It prints one line for each problem, then what each rule wants. Exit code 0 means passed, 1 means problems, and 2 means that something could not be checked, which is not a pass. `auxid validate --agent src/cpp/main.cpp` checks one file and is faster. `auxid explain <rule>` says more about a rule.

Before you say that you are done:

```bash
auxid validate --agent --since=HEAD
```

`--since=HEAD` also warns if a change since the last commit silences checks instead of fixing the code. Then test:

```bash
auxid test --agent
```

`auxid validate --agent --sanitize` builds the program again with sanitizers, and runs all tests and cases with it. It takes longer, and is worth it if there is any trusted code.

`auxid test --agent --untested` also says which code no test ran. For each place, ask what the task says about it, and write that as a case. Some places cannot be reached, such as a check for no memory. `--untested=main` only looks at what changed since that commit.

At the end, look for what the cases do not cover, with a second program such as `tests/reference.py`: as simple as possible, by the definitions in the task, however slow.

If you can start another agent, let it write that one. Give it the whole text of the task, word for word, and nothing about your program or how you understand the task. If you write both, both have the same misunderstandings, and comparing them finds none. If you cannot, write it from the text again, without the idea of the first one. Then:

```bash
auxid fuzz --agent --against="python3 tests/reference.py"
```

It changes the inputs of the cases and shows the smallest one on which the two disagree, as a case. Read the task again to see which one is right, and add it to the cases. Without `--against`, it finds crashes, endless loops and output that changes.

Before you write something that a library could do, look for one with `auxid packages <words>`.

`auxid build --agent` only compiles, `auxid test parser --agent` runs the tests with `parser` in their name, and `auxid run -- <arguments>` starts the program. They print the problems and nothing else. Add `--release` for an optimized build.

## Changing code by its name

```bash
auxid edit rename Parser::next advance
auxid edit replace Parser::next < new.txt
```

`rename` changes every use in the project, and none of another thing with the same name. `replace` takes the whole new function as input, so there is no need to repeat the old text. `auxid edit show Parser::next` prints it, and `auxid edit uses Parser::next` lists its uses. Both changes compile and validate afterwards, so you need not do it again, and `auxid edit undo` takes the last one back.

## Say what a function should do

At the top of a function, `AU_REQUIRES` says what callers must ensure, and `AU_ENSURES` what is true of the result. They are nothing in the program, but `auxid validate` calls the function with up to 200 made-up inputs, such as empty text, `-0`, a list with one item and the largest number, and shows the smallest one that breaks its promise. Nothing really runs. For each function that computes something, write them before the body:

```cpp
// The definition from the task, as simple as possible and however slow.
auto is_largest(i64 x, const Vec<i64> &all) -> bool
{
  bool found = false;
  for (const i64 other : all)
  {
    if (other > x)
      return false;
    found = found || other == x;
  }
  return found; // Without this, 0 would do for {-1}. So ask what else would get through.
}

auto largest(const Vec<i64> &all) -> i64
{
  AU_REQUIRES(!all.empty());
  AU_ENSURES(r, is_largest(r, all)); // error: AU_ENSURES failed: is_largest(r, all), because largest({-1}) returns 0
  i64 most = 0;
  for (const i64 x : all)
    most = std::max(most, x);
  return most;
}
```

If the task shows a result, write it down as it is, also at the top:

```cpp
auto count_words(StringView text) -> i64
{
  AU_EXAMPLE(count_words("a  b") == 2); // error: AU_EXAMPLE failed, because count_words("a  b") is 3
```

- `missing-goal` names functions for which nothing says what they should do. `weak-goal` says that wrong results would get through too, and shows one.
- Take the condition from the task and not from the code. One that only repeats the code is always true.
- The best ones compare with a slow definition, or go back: `parse(print(x)) == x`. Others are what never changes, such as the number of items after sorting.
- `AU_PROVEN;` asks `auxid prove` to show it for every input. For arithmetic without loops, Lean mostly finds the proof itself, or an input for which it is wrong.
- It works for numbers, enums, simple structs, `StringView`, `String`, `Span<const T>` and `Vec<T>`, where `T` is one of the first three. The last line of the report says which functions were not tried, and why. Those with a `HashMap`, files or global variables cannot be.

## New files

Do not write the boilerplate by hand. `auxid add` makes the files with their license header, module lines, namespace and test, adds them to `CMakeLists.txt`, and prints where to fill in code:

```bash
auxid add class HttpClient --about="Sends requests to one server." --agent
auxid add source parser --agent
auxid add test parser --agent
```

What they make passes as Strict already. In a project with modules, each file is a part of the module `@NAME@`, so `import @NAME@;` brings in all of them, and one part gets another with `import :parser;`. `auxid.toml` holds the name, author and license of the project.

## The library on one page

All of this is Strict as it stands. It is enough for most programs, so start from it, and look up only what is missing.

```cpp
namespace @NAME@
{
  struct Word
  {
    String text;
    u64 count = 0;
  };

  // String and StringView: split_whitespace, lines, split, trim, find, contains, starts_with, substr, ==, <.
  // A StringView borrows its text.
  // HashMap: insert_or_assign, insert_if_absent, get, get_mut, contains, erase, size, and a loop, in no order.
  auto count_words(StringView line, HashMap<String, u64> &counts) -> void
  {
    for (const StringView word : line.split_whitespace())
      if (auto count = counts.get_mut(word)) // Not const, or it cannot be changed.
        count->get() += 1;
      else
        counts.insert_or_assign(String(word), 1);
  }

  // Vec is std::vector. With std's algorithms, give the whole container: std::ranges::count(task.needs, 3).
  auto most_frequent(const HashMap<String, u64> &counts) -> Vec<Word>
  {
    Vec<Word> words;
    for (const auto &[text, count] : counts)
      words.push_back(Word{text, count});
    // sort(v), sort_by(v, comparison) and sort_unique(v) take any container, also a member such as task.needs.
    sort_by(words, [](const Word &a, const Word &b) -> bool {
      return a.count != b.count ? a.count > b.count : a.text < b.text;
    });
    return words;
  }

  // What can fail returns a Result. AU_TRY gives the value, or returns the error to the caller. There is no exception.
  auto print_words() -> Result<void>
  {
    HashMap<String, u64> counts;
    while (const auto line = AU_TRY(io::read_line())) // Without its line break. read_all() gives all of the input.
      count_words(*line, counts);
    String out;
    for (const Word &word : most_frequent(counts))
      out.append(String::format("{:>5} {}\n", word.count, word.text)); // As in std::format. push_back('c') adds a char.
    AU_TRY(io::print(out));
    return io::flush();
  }

  auto sum_file(StringView path) -> Result<i64>
  {
    const String text = AU_TRY(filesystem::read_file(path)); // Also write_file and append_file.
    i64 sum = 0;
    for (const StringView line : text.lines())
      sum = AU_TRY(checked_add(sum, AU_TRY(parse_int<i64>(line.trim()))));
    if (sum < 0)
      return fail("the sum is negative"); // `if (result.is_err()) result.unwrap_err().describe()` is its text.
    return sum;
  }

  // A class that keeps a view says so. Members, parameters and results say which one they mean.
  class AU_LIFETIME(a) Reader
  {
public:
    explicit Reader(StringView AU_IN(a) text) : m_text(text)
    {
    }

    auto next() -> Option<char>
    {
      AU_EXAMPLE(Reader("ab").next().value_or(' ') == 'a');
      if (m_at >= m_text.size())
        return nullopt;
      return m_text[m_at++];
    }

    auto rest() const -> StringView AU_IN(a)
    {
      return m_text.substr(m_at);
    }

private:
    StringView AU_IN(a) m_text;
    usize m_at = 0;
  };

  // A tree: std::make_unique<Node>(...) makes a node. For a graph or a list, SlotMap<T> gives keys that stay valid.
  struct Node
  {
    i64 value = 0;
    std::unique_ptr<Node> left;
    std::unique_ptr<Node> right;
  };

  // A function that calls itself needs a limit, or a long input uses up the stack.
  auto add_up(const Node &node, u32 depth = 0) -> Result<i64>
  {
    if (depth > 1000)
      return fail("too deep");
    i64 sum = node.value;
    if (node.left)
      sum += AU_TRY(add_up(*node.left, depth + 1));
    if (node.right)
      sum += AU_TRY(add_up(*node.right, depth + 1));
    return sum;
  }

  // Threads share what is in an Arc. It is const for them, so only a Mutex and an Atomic can change in it.
  struct Work
  {
    Vec<String> texts;
    Atomic<usize> next;
    Mutex<u64> sum;
  };

  auto total_size(Vec<String> texts, u32 threads) -> Result<u64>
  {
    const auto work = make_arc<Work>(std::move(texts));
    Vec<JThread> workers;
    for (u32 i = 0; i < threads; ++i)
      workers.push_back(AU_TRY(JThread::create([work]() -> void {
        u64 mine = 0;
        for (usize at = work->next.fetch_add(1); at < work->texts.size(); at = work->next.fetch_add(1))
          mine += work->texts[at].size();
        *work->sum.lock() += mine; // To take a value out: std::exchange(*work->sum.lock(), 0).
      })));
    for (JThread &worker : workers)
      worker.join();
    return *work->sum.lock();
  }
} // namespace @NAME@
```

What is not obvious from the code above:

- `read_line()`, `read_all()` and `read_file(path)` take up to 1 GiB. More is an error, or give a limit as the last argument. The text can have any bytes. On Windows, call `io::use_bytes()` first if they are not text.
- `io::print` collects the output, so printing many short lines is fast. `io::flush` writes it out, and says if that failed.
- `split(", ")` splits at the whole text and keeps empty parts, as in Python and Rust. `split_at_any_of(",;")` splits at each of these characters. `split_whitespace()` splits at spaces, tabs and line breaks, and gives no empty part. To split only once, use `find`, which gives `StringView::npos` if there is nothing, and `substr(pos, count)`, which is empty if `pos` is at the end.
- `read_line()` and `lines()` also take away a `\r` right before the line break. If that has to be an error, use `read_all()` and `split("\n")`.
- `trim()` takes away spaces, tabs and line breaks, and `trim(" ")` only spaces.
- `parse_int<i64>` takes `-7` and also `-0`, but no `+`, no spaces and no empty text. `parse_digits<i64>` takes digits only.
- A `HashMap<String, T>` finds a `StringView` without making a `String`. `get` and `get_mut` give an `Option` of a reference: `if (const auto x = map.get(key)) use(x->get());`.
- `checked_add`, `checked_sub`, `checked_mul`, `checked_div`, `checked_rem` and `checked_cast` return a `Result`. Ask it with `is_err()`, and get the value with `*result`.
- `env::arguments()` gives a `Result<Vec<String>>`, and the first one is the program itself. `main` returns the exit code.
- Without a limit that the task allows, use a loop with a `Vec` of what is still to do instead of a function that calls itself. `1+1+1+...` with 100000 parts is a tree that is 100000 levels deep, also without a parenthesis.

## What Strict allows

It is about borrows and raw pointers, and not about how a program is built. Write the usual algorithm first, and change it only if a report says so. All of these are fine:

- Any containers inside each other, also as members: a `Vec` in each node, a `HashMap<String, Vec<usize>>`, a tree of `std::unique_ptr`.
- Changing a container that is a member, in place, and a reference to one item while nothing is added: `Item &item = m_items[i];`.
- Loops with an index, `while` loops, `std::sort` and the other algorithms with a whole container, and lambdas that capture by reference and are used right away.
- Nodes that refer to each other by their index in one `Vec`, or by the key of a `SlotMap`. This is for graphs and lists, not something that every object needs.

## How to write code here

- `auto name(int x) -> int`, with the return type at the end. No exceptions, no RTTI, no `new` or `delete`, no `<iostream>`. Log with `auxid::get_thread_logger()`. Print with `io::print`, read with `io::read_line`, and get the command line from `env::arguments()`.
- A member that starts with `m_` is private.
- Own things by value, in a container or in a smart pointer. Check a smart pointer right before you use it: `if (p)`. Strict code may not follow a raw pointer at all, so ask a `HashMap` or `SlotMap` with `get(key)`, not `find(key)`: `if (const auto name = names.get(id)) use(name->get());`.
- To keep something to call, such as an event handler, use `Function<auto(StringView)->bool>`, not `std::function`. To own any class derived from `Shape`, use `DynBox<Shape>`.
- An overflow ends the program. For numbers from outside, use `checked_add`, `checked_mul`, `checked_cast<u32>(x)` and the like. They return an error.
- A function that takes text takes a `StringView`. A `String` turns into one by itself.
- For one of several types, use a `std::variant` and `match(shape, [](const Circle &c) -> f64 {...}, [](const Square &s) -> f64 {...})`, not `std::visit`. It needs exactly one case for each type, and all return the same type.
- To change two elements of one container together: `with_two_elements(items, i, j, [&](Item &a, Item &b) -> void {...})`. It ends the program if `i == j`, so check that first. `with_split_at(items, count, ...)` gives the first `count` and the rest.
- A number that `const` functions change too, such as a count, is a `Cell<u64>` with `get()` and `set(x)`, not `mutable`. For more than one thread it is an `Atomic<u64>`.
- Where running out of memory must not end the program, use `try_reserve`, `try_push_back`, `try_append` and `try_insert`. They return an error. For a `Vec` they are functions, as in `try_push_back(items, item)`, and members of the other containers.
- If a class or a result keeps a reference or a view, say what it comes from: `AU_LIFETIME(a)` on the class, `AU_IN(a)` on the member, parameter or result.
- `import auxid;` brings no macros. A file that uses `AU_LIFETIME`, `AU_IN`, `AU_REQUIRES` or `AU_TRY` needs `#include <auxid/macros.hpp>` before its imports, and one that uses `std::` needs its header there too, such as `<algorithm>` or `<memory>`. In a module, that goes between `module;` and the line that names the module:

```cpp
module;
#include <auxid/macros.hpp>
module @NAME@;
```

## Look things up

`auxid help HashMap` lists the members of a class of Auxid, and `auxid help HashMap::get` says more about one, with an example. It is offline, and shorter than reading the source in `libauxid`. It also knows macros (`auxid help AU_IN`) and the rules (`auxid help lambdas`).

## Do not do this without asking a person

- `AU_TRUSTED`, `AU_UNSAFE`, `AU_SEND`, `AU_SYNC` or `AU_SORTABLE`. They tell the validator to believe something that it cannot check.
- `AU_IN(static)` only to make an error go away.
- Changing `AU_PROFILE`, `auxid.toml` or compiler flags so that less is checked.

If the rules refuse code that you think is right, look for a simpler way to write it first: an index instead of a pointer, a copy instead of a reference, two statements instead of one. If there is none, say so and explain why.

## If the program goes wrong

`auxid debug why <program>` says where it crashes, `auxid debug hang <program>` where it is stuck, and `auxid debug who <value> <file>:<line> <program>` what changes a value. Each runs the program once and then ends by itself. A debug build, as `auxid build` makes it, has what they need.

If something is slow, do not guess: `auxid profile --agent` lists the functions and lines that cost the most time, and with `--memory` the most memory.
