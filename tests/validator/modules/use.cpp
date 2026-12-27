#include <auxid/validator.hpp>
import shapes;
AU_PROFILE(strict);

auto good(const int &x) -> const int &
{
  const int y = 2;
  return shapes::first(x, y);
}

// The promise of a class in a module.
auto size_of(const shapes::Open &open) -> int
{
  return *open.size;
}

auto bad(const int &x) -> const int &
{
  const int y = 2;
  return shapes::first(y, x); // expect: dangling-borrow
}

auto lambdas_of_a_module(const Marks &m) -> int
{
  return m.pick(3) + m.pick(3, IS_TWO) + Has().n;
}
