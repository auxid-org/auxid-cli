module;
#include <memory>
#include <auxid/validator.hpp>
export module shapes;
AU_PROFILE(strict);

export namespace shapes
{
  struct Open
  {
    Open();
    Open(const Open &) = delete;
    std::unique_ptr<int> size;
    AU_INVARIANT(size != nullptr);
  };

  auto first(const int &AU_IN(a) x, const int &AU_IN(b) y) -> const int &AU_IN(a);
}

// Lambdas that are written in here, and called in a file that imports this. A build leaves out the function around them.
export struct Marks
{
  template <typename F> auto pick(int last, F &&filter) const -> int
  {
    for (int i = 0; i < last; ++i)
      if (filter(i))
        return i;
    return last;
  }
  auto pick(int last) const -> int
  {
    return pick(last, [](int) -> bool { return true; });
  }
};
export inline constexpr auto IS_TWO = [](int x) -> bool { return x == 2; };
export struct Has
{
  int n = Marks().pick(4, [](int x) -> bool { return x == 3; });
};
