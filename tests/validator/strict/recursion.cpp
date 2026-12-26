// Functions that call themselves. How deep they get is only guessed, so these are warnings.
#include <auxid/validator.hpp>

#include <array>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

AU_PROFILE(strict);

constexpr int MOST = 200;

struct Node
{
  int value = 0;
  std::unique_ptr<Node> left;
  std::unique_ptr<Node> right;
};

// ---- Nothing shows a limit

auto add_up(const Node &n) -> int
{
  int sum = n.value;
  if (n.left)
    sum ^= add_up(*n.left); // expect: recursion
  if (n.right)
    sum ^= add_up(*n.right);
  return sum;
}

struct Flat
{
  std::size_t left = 0;
  std::vector<std::size_t> args;
};

auto by_index(std::size_t i, const std::vector<Flat> &all) -> std::size_t
{
  std::size_t most = by_index(all.at(i).left, all); // expect: recursion
  for (const std::size_t a : all.at(i).args)
    most = std::max(most, by_index(a, all));
  return most;
}

auto sum_to(unsigned n) -> unsigned
{
  return n < 1 ? 0 : n ^ sum_to(n - 1); // expect: recursion
}

auto is_odd(unsigned n) -> bool;

auto is_even(unsigned n) -> bool
{
  return n == 0 || is_odd(n - 1); // expect: recursion
}

auto is_odd(unsigned n) -> bool
{
  return n != 0 && is_even(n - 1);
}

auto next_char(std::string_view text, std::size_t at) -> std::size_t
{
  return at >= text.size() || text[at] != ' ' ? at : next_char(text, at + 1); // expect: recursion
}

struct Add;

struct Number
{
  int n = 0;
};

using Tree = std::variant<Number, std::unique_ptr<Add>>;

struct Add
{
  Tree a;
  Tree b;
};

struct Shape
{
  virtual ~Shape() = default;
  virtual auto area() const -> int = 0;
};

struct Group final : Shape
{
  std::vector<std::unique_ptr<Shape>> parts;

  auto area() const -> int override
  {
    int sum = 0;
    for (const auto &p : parts)
      if (p)
        sum ^= p->area(); // expect: recursion
    return sum;
  }
};

// The depth is passed on, but this way around does not count it.
class Half
{
public:
  auto expr(int depth) -> bool
  {
    if (depth > MOST)
      return false;
    if (m_at > 5)
      return expr(depth + 1);
    return m_at > 3 ? expr(depth) : true; // expect: recursion
  }

private:
  int m_at = 0;
};

// The stack ends long before this limit.
constexpr int TOO_MANY = 50000;

auto too_far(const Node &n, int depth) -> std::optional<int>
{
  if (depth > TOO_MANY)
    return std::nullopt;
  if (n.left)
    return too_far(*n.left, depth + 1); // expect: recursion
  return n.value;
}

// Calls have a limit here, but a long sum does not get to one.
class Evaluator
{
public:
  auto sum(const Node &n) -> int
  {
    if (n.value == 1 && n.right)
      return call(*n.right);
    return n.left ? sum(*n.left) : n.value; // expect: recursion
  }

private:
  auto call(const Node &n) -> int
  {
    if (m_calls >= MOST)
      return 0;
    ++m_calls;
    const int result = sum(n);
    --m_calls;
    return result;
  }

  int m_calls = 0;
};

// The helper counts something else, in a copy.
struct Place
{
  int at = 0;
};
auto wrapped(Place p, int size) -> int
{
  int at = p.at;
  if (at < 0)
    at += size;
  p.at += 1;
  return p.at > MOST ? 0 : at;
}
auto pick(const Node &n) -> int
{
  const int at = wrapped(Place{n.value}, 9);
  return n.left ? pick(*n.left) : at; // expect: recursion
}

// The helper counts what it wrote, and nothing here asks whether that is too much.
class Writer
{
public:
  auto full() const -> bool
  {
    return m_cells > MOST;
  }

  auto write(const Node &n) -> bool
  {
    if (!grow())
      return false;
    return !n.left || write(*n.left); // expect: recursion
  }

private:
  auto grow() -> bool
  {
    m_cells ^= 0;
    ++m_cells;
    return m_cells != 0;
  }

  unsigned m_cells = 0;
};

// The number decides something here, but it does not end anything.
class Blocks
{
public:
  auto write(const Node &n) -> bool
  {
    if (!grow(8))
      return false;
    return !n.left || write(*n.left); // expect: recursion
  }

private:
  auto grow(unsigned size) -> bool
  {
    if (m_used > 32 && size < 100)
    {
      m_used = 0;
      ++m_blocks;
    }
    m_used ^= 0;
    m_used++;
    return m_blocks != 0 || m_used != 0;
  }

  unsigned m_used = 0;
  unsigned m_blocks = 0;
};

// Another large number is not the limit.
constexpr int MOST_VALUE = 50000;
auto add_small(const Node &n) -> int
{
  int sum = n.value > MOST_VALUE ? 0 : n.value;
  if (n.left)
    sum ^= add_small(*n.left); // expect: recursion
  return sum;
}

// ---- A limit

auto with_depth(const Node &n, int depth) -> std::optional<int>
{
  if (depth > MOST)
    return std::nullopt;
  if (n.left)
    return with_depth(*n.left, depth + 1);
  return n.value;
}

auto down(const Node &n, int left) -> int
{
  AU_REQUIRES(left <= MOST);
  return left > 0 && n.left ? down(*n.left, left - 1) : n.value;
}

class Parser
{
public:
  auto expr(int depth) -> bool
  {
    return term(depth) && (m_at < 7 || term(depth));
  }

private:
  auto term(int depth) -> bool
  {
    m_at ^= 1;
    if (m_at == 1)
    {
      depth += 1;
      if (too_deep(depth))
        return false;
      return expr(depth);
    }
    const int inner = depth + 1;
    return m_at == 2 ? term(inner) : true;
  }

  auto too_deep(int depth) const -> bool
  {
    return depth > MOST;
  }

  int m_at = 0;
};

class Counts
{
public:
  auto value() -> bool
  {
    if (!enter())
      return false;
    const bool ok = m_other > 0 ? value() : true;
    --m_depth;
    return ok;
  }

private:
  auto enter() -> bool
  {
    return ++m_depth <= MOST;
  }

  int m_depth = 0;
  int m_other = 0;
};

// The call is inside the comparison.
class Inside
{
public:
  auto value() -> int
  {
    int result = 0;
    if (m_depth < MOST)
    {
      ++m_depth;
      result = value();
      --m_depth;
    }
    return result;
  }

private:
  int m_depth = 0;
};

auto sorted(std::span<const int> v) -> bool
{
  if (v.size() < 2)
    return true;
  const std::size_t middle = v.size() / 2;
  return v[middle - 1] <= v[middle] && sorted(v.first(middle)) && sorted(v.subspan(middle));
}

auto search(std::span<const int> v, std::size_t from, std::size_t to, int x) -> bool
{
  if (from >= to)
    return false;
  const std::size_t middle = std::midpoint(from, to);
  return v[middle] == x || search(v, from, middle, x) || (middle + 1 < to && search(v, middle + 1, to, x));
}

auto gcd(unsigned a, unsigned b) -> unsigned
{
  return b == 0 ? a : gcd(b, a % b);
}

auto digits(unsigned n) -> unsigned
{
  return n < 10 ? 1 : digits(n / 10);
}

auto known(const Node &n) -> int
{
  // The parser that makes these allows 200 levels.
  AU_TRUSTED("at most 200 levels") return n.left ? known(*n.left) : n.value;
}

// Not a cycle: another function with the same name.
auto twice(int x) -> long
{
  return x;
}

auto twice(long x) -> long
{
  return x > 0 ? twice(1) : 0;
}

// ---- Lists whose nodes free each other

struct Item
{
  int value = 0;
  std::unique_ptr<Item> next; // expect: recursion
};

struct Maybe
{
  std::optional<std::unique_ptr<Maybe>> next; // expect: recursion
};

struct Freed
{
  int value = 0;
  std::unique_ptr<Freed> next;
};

class FreedList
{
public:
  FreedList() = default;
  FreedList(const FreedList &) = delete;
  auto operator=(const FreedList &) -> FreedList & = delete;

  ~FreedList()
  {
    for (int i = 0; i < 1000000 && m_first; ++i)
    {
      std::unique_ptr<Freed> next = std::move(m_first->next);
      m_first = std::move(next);
    }
  }

private:
  std::unique_ptr<Freed> m_first;
};

struct Folder
{
  std::unique_ptr<Folder> link;
  std::vector<Folder> folders;
};

// A limit that is not a constant, but has a name that says what it is.
class Walker
{
public:
  explicit Walker(unsigned deepest) : m_deepest(deepest)
  {
  }

  auto sum(const Node &n, unsigned deep) const -> int
  {
    if (deep >= m_deepest)
      return 0;
    return n.left ? sum(*n.left, deep + 1) : n.value;
  }

  // The length of the input is no limit.
  auto spaces(std::string_view text, unsigned at) const -> unsigned
  {
    if (at >= m_length)
      return 0;
    return text.empty() ? at : spaces(text, at + 1); // expect: recursion
  }

  // Only compared, and not counted.
  auto same(const Node &n, unsigned deep) const -> int
  {
    if (deep >= m_deepest)
      return 0;
    return n.left ? same(*n.left, deep) : n.value; // expect: recursion
  }

  // The limit runs away.
  auto away(const Node &n, unsigned deep) -> int
  {
    if (deep >= m_deepest)
      return 0;
    ++m_deepest;
    return n.left ? away(*n.left, deep + 1) : n.value; // expect: recursion
  }

  // It goes on either way.
  auto either(const Node &n, unsigned deep) const -> int
  {
    int more = 0;
    if (deep >= m_deepest)
      more = 1;
    return n.left ? either(*n.left, deep + 1) : more; // expect: recursion
  }

private:
  unsigned m_deepest;
  unsigned m_length = 5;
};
