// Maps and sets.
#include <auxid/validator.hpp>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

AU_PROFILE(strict);

using Ages = std::map<std::string, int>;

struct Id
{
  int value = 0;

  auto operator<(const Id &other) const -> bool
  {
    return value < other.value;
  }
};

struct Unordered
{
  int value = 0;
};

struct Backwards
{
  auto operator()(int a, int b) const -> bool
  {
    return a > b;
  }
};

auto fine(Ages &ages) -> int
{
  ages["a"] = 1;
  ages.insert({"b", 2});
  ages.emplace("c", 3);
  if (ages.insert({"d", 4}).second)
    ages.erase("d");
  int sum = 0;
  for (auto &[name, age] : ages)
    sum += ++age;
  const auto it = ages.find("a");
  return it == ages.end() ? sum : it->second;
}

auto remove_zeros(std::unordered_map<int, int> &m) -> void
{
  for (auto it = m.begin(); it != m.end();)
    if (it->second == 0)
      it = m.erase(it);
    else
      ++it;
}

auto own_order() -> std::size_t
{
  std::set<Id> ids;
  ids.insert(Id{1});
  return ids.size();
}

auto no_order() -> std::size_t
{
  const std::set<Unordered> ids; // expect: unknown-library
  return ids.size();             // expect: unknown-library
}

auto other_order() -> std::size_t
{
  const std::set<int, Backwards> ids; // expect: unknown-library
  return ids.size();                  // expect: unknown-library
}

auto not_found(const Ages &ages) -> int
{
  const auto it = ages.find("a");
  return it->second; // expect: maybe-empty
}

auto may_add(Ages &ages) -> int
{
  const int &a = ages["a"];
  ages["b"] = 2;
  return a; // expect: invalidated-borrow
}

auto erased_in_loop(Ages &ages) -> void
{
  for (const auto &[name, age] : ages) // expect: invalidated-borrow
    if (age == 0)
      ages.erase("a");
}

auto keeps_a_view() -> std::size_t
{
  std::map<int, std::string_view> names;
  {
    const std::string name = "a";
    names[1] = name;
  }
  return names.size(); // expect: dangling-borrow
}

auto hidden_view() -> std::size_t
{
  std::map<int, std::string_view> names;
  const std::string name = "a";
  names.try_emplace(1, name); // expect: unknown-library
  return names.size();
}

// Behind something like a lock, the map has no name. That is said once for each place, and not again for what follows.
struct Holder
{
  Ages ages;
};

class Locked
{
public:
  auto operator->() const -> const Holder *
  {
    return &m_holder;
  }

private:
  Holder m_holder;
};

auto behind(const Locked &locked) -> int
{
  const auto it = locked->ages.find("a"); // expect: unknown-library
  if (it == locked->ages.end())           // expect: unknown-library
    return 0;
  return it->second;
}

auto behind_with_name(const Locked &locked) -> int
{
  const auto &ages = locked->ages;
  const auto it = ages.find("a");
  if (it == ages.end())
    return 0;
  return it->second;
}
