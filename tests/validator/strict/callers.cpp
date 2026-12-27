// Functions that only trusted code may call.
#include <auxid/validator.hpp>
AU_PROFILE(strict);
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

class AU_LIFETIME(t) Text
{
  const char *AU_IN(t) m_data = "";
  std::size_t m_size = 0;

public:
  Text() = default;

  AU_NEEDS_TRUSTED("data points at size chars")
  constexpr Text(const char *AU_IN(t) data, std::size_t size) : m_data(data), m_size(size)
  {
  }

  [[nodiscard]] auto size() const -> std::size_t
  {
    return m_size;
  }

  AU_NEEDS_TRUSTED("i is below size()") [[nodiscard]] auto get_unchecked(std::size_t i) const -> char
  {
    AU_TRUSTED("the caller's promise") return m_data[i];
  }

  // Checks first, so anyone may call it.
  [[nodiscard]] auto at(std::size_t i) const -> char
  {
    if (i >= m_size)
      return '\0';
    AU_TRUSTED("checked above") return get_unchecked(i);
  }

  [[nodiscard]] auto still_strict(std::size_t i) const -> char
  {
    return get_unchecked(i); // expect: needs-trusted
  }

  [[nodiscard]] static auto dash() -> Text AU_IN(static)
  {
    AU_TRUSTED("one char") return Text("-", 1);
  }
};

auto good(const Text &t) -> char
{
  const std::optional<Text> copy = t;
  std::vector<Text> all;
  all.push_back(Text::dash());
  return copy ? copy->at(3) : all[0].at(3);
}

auto bad(const Text &t) -> char
{
  return t.get_unchecked(100); // expect: needs-trusted
}

auto bad_view() -> std::size_t
{
  const Text t("x", 100); // expect: needs-trusted
  return t.size();
}

auto temporary() -> std::size_t
{
  return Text("x", 100).size(); // expect: needs-trusted
}

auto braces() -> Text AU_IN(static)
{
  return {"x", 100}; // expect: needs-trusted
}

auto inside_optional() -> std::size_t
{
  std::optional<Text> t;
  t.emplace("x", 100); // expect: needs-trusted expect: unknown-library
  return t ? t->size() : 0;
}

auto inside_vector() -> void
{
  std::vector<Text> t;
  t.emplace_back("x", 100); // expect: needs-trusted expect: unsupported
}

auto inside_unique() -> void
{
  const auto t = std::make_unique<Text>("x", 100); // expect: needs-trusted expect: unsupported
}

// Trusted code that does not know what it builds cannot vouch for it.
template <typename T, typename... Args> auto build(Args &&...args) -> T
{
  AU_TRUSTED("forwards everything") return T(std::forward<Args>(args)...);
}

template <typename T, typename... Args> auto build_deeper(Args &&...args) -> T
{
  AU_TRUSTED("forwards everything") return build<T>(std::forward<Args>(args)...);
}

auto inside_ours() -> std::size_t
{
  return build<Text>("x", 100).size(); // expect: needs-trusted
}

auto inside_ours_deeper() -> std::size_t
{
  return build_deeper<Text>("x", 100).size(); // expect: needs-trusted
}

auto ours_with_a_safe_one(const Text &t) -> std::size_t
{
  return build<Text>(t).size();
}

// A template that names the class knows what it does.
template <typename N> auto first_char(const N &n) -> Text
{
  AU_TRUSTED("one char, for any n") return n > 0 ? Text("+", 1) : Text("-", 1);
}

auto uses_first_char() -> std::size_t
{
  return first_char(3).size();
}

AU_NEEDS_TRUSTED("x is not zero") constexpr auto divide(int x) -> int
{
  return x;
}

auto by_name() -> int
{
  auto (*const f)(int)->int = divide; // expect: needs-trusted
  return f == nullptr ? 0 : 1;
}

template <typename F> auto apply(F f) -> int
{
  return f ? f(0) : 0;
}

auto as_argument() -> int
{
  return apply(divide); // expect: needs-trusted
}

auto in_a_lambda() -> int
{
  const auto f = [](int x) -> int { return divide(x); }; // expect: needs-trusted
  return f(0);
}

const int g_divided = divide(0); // expect: needs-trusted
constexpr Text g_text("x", 100);   // expect: needs-trusted expect: not-sync

auto by_default(int x = divide(0)) -> int // expect: needs-trusted
{
  return x;
}

auto uses_default() -> int
{
  return by_default();
}

struct Member
{
  int m_x = divide(0); // expect: needs-trusted
};

auto uses_member() -> int
{
  return Member().m_x;
}

struct Shape
{
  Shape() = default;
  Shape(const Shape &) = delete;
  auto operator=(const Shape &) -> Shape & = delete;
  virtual ~Shape() = default;
  virtual auto side(int i) const -> int = 0;
};

struct Square final : Shape
{
  AU_NEEDS_TRUSTED("i is below 4") auto side(int i) const -> int override // expect: annotation-mismatch
  {
    return i;
  }
};

AU_NEEDS_TRUSTED("") auto silent() -> void // expect: trusted-reason
{
}

struct Odd
{
  AU_NEEDS_TRUSTED("nobody can promise") ~Odd() // expect: spec
  {
  }
};

// Text that ends in a null character.
class AU_LIFETIME(n) Name
{
  const char *AU_IN(n) m_data;

public:
  constexpr Name(AU_NULL_TERMINATED const char *AU_IN(n) data) : m_data(data)
  {
  }

  AU_NULL_TERMINATED [[nodiscard]] auto c_str() const -> const char *AU_IN(n)
  {
    AU_TRUSTED("the constructor needs it") return m_data;
  }

  AU_NULL_TERMINATED [[nodiscard]] auto not_known() const -> const char *AU_IN(n)
  {
    return m_data; // expect: raw-pointer
  }

  [[nodiscard]] auto data() const -> const char *AU_IN(n)
  {
    return m_data;
  }
};

auto open_file(AU_NULL_TERMINATED const char *path) -> int
{
  const Name again(path);
  const char *const either = path == nullptr ? "a" : "b";
  const Name third(either);
  return again.c_str() == third.c_str() ? 0 : 1;
}

auto names(const std::string &s, const Name &n) -> int
{
  const char literal[] = "local";
  const Name local(literal);
  return open_file("x") + open_file(s.c_str()) + open_file(n.c_str()) + open_file(literal);
}

auto not_terminated(const Name &n, const char *p) -> int
{
  const char letters[2] = {'a', 'b'};
  const Name bad_array(letters); // expect: raw-pointer
  const Name bad_pointer(p); // expect: raw-pointer
  const Name converted = p; // expect: raw-pointer
  return open_file(n.data()) + // expect: raw-pointer
         open_file(p); // expect: raw-pointer
}

auto can_change(AU_NULL_TERMINATED const char *path, const char *other) -> int
{
  path = other;
  return open_file(path); // expect: raw-pointer
}

auto by_reference(AU_NULL_TERMINATED const char *path, const char *other) -> int
{
  const char *&same = path;
  same = other;
  return open_file(path); // expect: raw-pointer
}

auto hidden_text(const char *AU_IN(static) p) -> void
{
  const Name fine = build<Name>("x");
  const Name bad = build<Name>(p); // expect: raw-pointer
}

auto text_by_name() -> int
{
  auto (*const f)(const char *)->int = open_file; // expect: annotation-mismatch
  return f == nullptr ? 0 : 1;
}

// In a template, the mark only means something for char pointers.
template <typename T> auto show(AU_NULL_TERMINATED const T &x) -> int
{
  if constexpr (std::is_convertible_v<const T &, const char *>)
    return open_file(x);
  else
    return 0;
}

template <typename... Args> auto show_all(AU_NULL_TERMINATED Args &&...args) -> int
{
  return (0 + ... + show(std::forward<Args>(args)));
}

template <typename T> auto show_unmarked(const T &x) -> int
{
  return show(x); // expect: raw-pointer
}

auto shows(const char *p) -> int
{
  int sum = show("text") + show(3) + show_all("text", 4, 2.5) + show_unmarked(5);
  sum += show(p) + show_unmarked(p); // expect: raw-pointer
  sum += show_all(1, p); // expect: raw-pointer
  return sum;
}

auto declared_twice(AU_NULL_TERMINATED const char *s) -> int;

auto declared_twice(const char *s) -> int // The mark on the first one counts.
{
  return open_file(s);
}

auto uses_declared_twice(const char *p) -> int
{
  return declared_twice(p); // expect: raw-pointer
}

// Nothing runs in these constructors, so `x{}` never makes the compiler write their body. The promise counts anyway.
class Exclusive
{
protected:
  AU_NEEDS_TRUSTED("only one at a time") constexpr Exclusive() = default;
};

class NoPromise final : public Exclusive
{
public:
  constexpr NoPromise() = default;
};

class WithPromise final : public Exclusive
{
public:
  AU_TRUSTED("really only one at a time") constexpr WithPromise() {}
};

template<typename L> class Holds
{
public:
  constexpr Holds() = default;

private:
  L m_lock{}; // expect: needs-trusted expect: needs-trusted
};

struct HasOne
{
  NoPromise one;
};

auto zeroed() -> void
{
  const NoPromise a{}; // expect: needs-trusted
  const Holds<NoPromise> b; // expect: needs-trusted
  const Holds<HasOne> c{}; // expect: needs-trusted
  const Holds<WithPromise> fine{};
  static_cast<void>(a);
  static_cast<void>(b);
  static_cast<void>(c);
  static_cast<void>(fine);
}
