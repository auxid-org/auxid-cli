// What may go to another thread. `go` and `both` stand for a real thread library.
#include <auxid/validator.hpp>
AU_PROFILE(strict);
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

template <typename F>
AU_TRUSTED("the thread owns its copy of f, and is joined")
auto go(AU_NEEDS_SEND F AU_IN(static) &&f) -> void
{
  std::thread t(std::forward<F>(f));
  t.join();
}

template <typename F, typename... Args>
AU_TRUSTED("the thread owns its copies, and is joined")
auto go_with(AU_NEEDS_SEND F &&f, AU_NEEDS_SEND Args AU_IN(static) &&...args) -> void
{
  std::thread t(std::forward<F>(f), std::forward<Args>(args)...);
  t.join();
}

template <typename T>
AU_TRUSTED("both threads are joined before it returns")
auto both(auto (*f)(const T &)->void, AU_NEEDS_SYNC const T &x) -> void
{
  std::thread a(f, std::cref(x));
  std::thread b(f, std::cref(x));
  a.join();
  b.join();
}

template <typename T> auto look(const T &) -> void
{
}

template <typename T> auto look_at(const int &, const T &) -> void
{
}

// ---- Types that count owners, with and without an atomic counter

class AU_TRUSTED("owns the block") Local
{
  long *m_count;

public:
  AU_TRUSTED("makes the block") Local() : m_count(new long(1)) {}
  AU_TRUSTED("adds an owner") Local(const Local &o) : m_count(o.m_count) { ++*m_count; }
  auto operator=(const Local &) -> Local & = delete;
  AU_TRUSTED("the last owner frees it") ~Local()
  {
    if (--*m_count == 0)
      delete m_count;
  }
};

template <typename T>
class AU_TRUSTED("owns the block") AU_SEND("the count is atomic, and nobody can change the value")
    AU_SYNC("the count is atomic, and nobody can change the value") Shared
{
  struct Block
  {
    std::atomic<long> count = 1;
    T value;
  };
  Block *m_block;

public:
  AU_TRUSTED("makes the block") explicit Shared(T v) : m_block(new Block{1, std::move(v)}) {}
  AU_TRUSTED("adds an owner") Shared(const Shared &o) : m_block(o.m_block) { ++m_block->count; }
  auto operator=(const Shared &) -> Shared & = delete;
  AU_TRUSTED("the last owner frees it") ~Shared()
  {
    if (--m_block->count == 0)
      delete m_block;
  }
  AU_TRUSTED("alive while this is") auto operator*() const -> const T & { return m_block->value; }
};

template <typename T>
class AU_SEND("only one thread can have it", send) AU_SYNC("the lock lets one thread in at a time", send) Guarded
{
  T m_value;

public:
  explicit Guarded(T v) : m_value(std::move(v)) {}
  AU_TRUSTED("stands for a lock") auto set(T v) const -> void { const_cast<T &>(m_value) = std::move(v); }
};

template <typename T> class AU_SEND("only for tags", any) Tagged
{
  int m_id = 0;

public:
  auto id() const -> int { return m_id; }
};

// ---- Plain values, and what they are made of

struct Point
{
  int x = 0;
  std::array<std::string, 2> names;
  auto sum() const -> int { return x; }
};

struct Holder
{
  std::vector<std::optional<Local>> all;
};

struct Child : Holder
{
};

struct List
{
  int value = 0;
  std::unique_ptr<List> next; // expect: recursion
};

struct Sneaky
{
  long hits = 0;
  auto peek() const -> void
  {
    AU_TRUSTED("counts") const_cast<long &>(hits)++;
  }
};

template <typename T> struct SneakyTemplate
{
  T hits{};
  auto peek() const -> void
  {
    AU_TRUSTED("counts") const_cast<T &>(hits)++;
  }
};

auto plain() -> void
{
}

auto accepted() -> void
{
  const std::string s = "x";
  Point p;
  go([s, p]() -> void { static_cast<void>(s.size() + p.names.size()); });
  go([p = std::make_unique<Point>()]() -> void { static_cast<void>(p); });
  go([l = List()]() -> void { static_cast<void>(l); });
  go(plain);
  go_with(look<int>, 1);
  go_with(look<std::string>, std::string("x"));
  go_with([](const char *) -> void {}, "literal");
  SneakyTemplate<long>().peek();
  const Shared<int> shared(1);
  go([shared]() -> void { static_cast<void>(*shared); });
  const Shared<Guarded<std::vector<int>>> counter{Guarded<std::vector<int>>(std::vector<int>())};
  go([counter]() -> void { (*counter).set(std::vector<int>()); });
  go([t = Tagged<Local>()]() -> void { static_cast<void>(t.id()); });
  both<Point>(look<Point>, p);
  both<List>(look<List>, List());
  both<Shared<int>>(look<Shared<int>>, shared);
}

auto refused() -> void
{
  const Local local;
  go([local]() -> void { static_cast<void>(local); });              // expect: not-send
  go_with(look_at<Local>, 1, local);                                 // expect: not-send
  both<Local>(look<Local>, local);                                  // expect: not-sync
  go([h = Holder()]() -> void { static_cast<void>(h); });           // expect: not-send
  go([c = Child()]() -> void { static_cast<void>(c); });            // expect: not-send
  go([f = [local]() -> void { static_cast<void>(local); }]() -> void { f(); }); // expect: not-send
  const Shared<Holder> shared{Holder()};
  go([shared]() -> void { static_cast<void>(*shared); });           // expect: not-send
  go([s = Sneaky()]() -> void { s.peek(); });                       // expect: not-send
  both<Sneaky>(look<Sneaky>, Sneaky());                             // expect: not-sync
  both<SneakyTemplate<long>>(look<SneakyTemplate<long>>, SneakyTemplate<long>()); // expect: not-sync
  go([g = Guarded<Local>(local)]() -> void { static_cast<void>(g); }); // expect: not-send
  const Shared<Guarded<Local>> deep{Guarded<Local>(local)};
  go([deep]() -> void { static_cast<void>(deep); });                // expect: not-send
}

// ---- Borrows

auto borrows() -> void
{
  int n = 0;
  const std::string s = "x";
  go([&n]() -> void { n = 1; });                                    // expect: lifetime-mismatch
  go([&s]() -> void { static_cast<void>(s.size()); });              // expect: lifetime-mismatch
  go_with([](int, std::string_view) -> void {}, 1, std::string_view(s)); // expect: lifetime-mismatch
}

// Waits for its threads, so it can lend them something.
template <typename F, typename G>
AU_TRUSTED("both threads are joined before it returns") auto scoped(AU_NEEDS_SEND F f, AU_NEEDS_SEND G g) -> void
{
  std::thread a(std::move(f));
  std::thread b(std::move(g));
  a.join();
  b.join();
}

auto lending() -> void
{
  int n = 0;
  int m = 0;
  const Point p;
  scoped([&n, &p]() -> void { n = p.sum(); }, [&m, &p]() -> void { m = p.sum(); });
  scoped([&n]() -> void { n = 1; }, [&n]() -> void { n = 2; });     // expect: unsequenced // expect: invalidated-borrow
  Guarded<int> open(1);
  scoped([&open]() -> void { open.set(1); }, [&open]() -> void { open.set(2); });
  Sneaky sneaky;
  scoped([&sneaky]() -> void { sneaky.peek(); }, [&sneaky]() -> void { sneaky.peek(); }); // expect: not-send
}

// ---- Classes that others derive from

struct Open
{
  virtual auto run() const -> void {}
  virtual ~Open() = default;
};

struct AU_SEND("no members") AU_SYNC("no members") Promised
{
  virtual auto run() const -> void {}
  virtual ~Promised() = default;
};

struct Kept final : Promised
{
  int n = 0;
};

struct Broken final : Promised // expect: not-send // expect: not-sync
{
  Local local;
};

struct Last final : Open
{
};

auto derived(const Open &o, const Promised &p) -> void
{
  go([o = std::make_unique<Open>()]() -> void { static_cast<void>(o); }); // expect: not-send
  go([o = std::make_unique<Promised>()]() -> void { static_cast<void>(o); });
  go([o = std::make_unique<Last>()]() -> void { static_cast<void>(o); });
  scoped([&o]() -> void { o.run(); }, []() -> void {});             // expect: not-send
  scoped([&p]() -> void { p.run(); }, []() -> void {});
}

struct Runner
{
  Local local;
  int n = 0;
  auto start() -> void
  {
    scoped([this]() -> void { n = 1; }, []() -> void {});           // expect: not-send
  }
};

// ---- Starting a thread without saying so, and ways around the mark

template <typename T>
AU_TRUSTED("joined") auto silent(auto (*f)(const T &)->void, const T &x) -> void
{
  std::thread a(f, std::cref(x));
  a.join();
}

template <typename F> auto passes_on(F AU_IN(static) f) -> void
{
  go(std::move(f)); // expect: not-send
}

struct Starter
{
  AU_TRUSTED("nothing") virtual auto start(const Local &) -> void {}
  virtual ~Starter() = default;
};

struct Hidden final : Starter
{
  auto start(AU_NEEDS_SEND const Local &) -> void override {}       // expect: annotation-mismatch
};

struct Pool
{
  Local local;
  AU_NEEDS_SYNC AU_TRUSTED("joined") auto start() const -> void {}
};

template <typename F> class Worker
{
public:
  AU_TRUSTED("joined") explicit Worker(AU_NEEDS_SEND F AU_IN(static) f) { std::thread(std::move(f)).join(); }
};

auto around(const Local &local, const Pool &pool) -> void
{
  silent<int>(look<int>, 1);
  silent<Local>(look<Local>, local);                                // expect: not-send
  passes_on([]() -> void {});
  passes_on([local]() -> void { static_cast<void>(local); });
  auto (*f)(const Local &)->void = look<Local>;
  auto (*g)(auto (*)(const Local &)->void, const Local &)->void = both<Local>; // expect: annotation-mismatch
  if (g)
    g(f, local);
  pool.start();                                                     // expect: not-sync
  const Worker<auto (*)()->void> starts(accepted);
  const auto l = [local]() -> void { static_cast<void>(local); };
  const Worker<decltype(l)> w(l);                                   // expect: not-send
}

// ---- Marks

class AU_SEND("") NoReason // expect: trusted-reason
{
};

class AU_SEND("a reason", maybe) Unknown // expect: spec
{
};

// ---- Globals, which every thread can use without being handed them

constinit const int limit = 3;
constexpr std::string_view title = "title";
constexpr std::array<const char *, 2> names{"a", "b"};
const int &same = limit;
constinit const Tagged<int> tagged{};

struct AU_SEND("only one thread at a time has it") Alone
{
  AU_TRUSTED("the only one that has it") auto next() const -> int { return ++const_cast<int &>(m_n); }

private:
  int m_n = 0;
};

constinit const Alone alone{};             // expect: not-sync

// A lock of a kernel: only trusted code can derive from its base, and that is the promise.
class AU_SEND("whoever derives from it promises that") AU_SYNC("whoever derives from it promises that") Lock
{
public:
  Lock(const Lock &) = delete;
  auto operator=(const Lock &) -> Lock & = delete;

protected:
  AU_NEEDS_TRUSTED("that it is a lock") constexpr Lock() {}
  ~Lock() = default;
};

class Spin final : public Lock
{
public:
  AU_TRUSTED("only one gets out of take()") constexpr Spin() {}
  AU_TRUSTED("stands for a lock") auto take() const -> int { return ++const_cast<int &>(m_n); }

private:
  int m_n = 0;
};

class Unsaid : public Lock
{
public:
  AU_TRUSTED("does not say it for those that derive from it") constexpr Unsaid() {}
  AU_TRUSTED("stands for a lock") auto take() const -> int { return ++const_cast<int &>(m_n); }

private:
  int m_n = 0;
};

template <typename T, typename L>
class AU_SEND("owns its value", send) AU_SYNC("the lock lets one thread in at a time", send) Behind
{
  L m_lock;
  T m_value{};

public:
  auto take() const -> int { return m_lock.take(); }
};

constinit const Spin spin{};
constinit const Behind<Alone, Spin> behind{};
constinit const Behind<int, Unsaid> unsaid{}; // expect: not-sync
AU_TRUSTED("only the main thread uses it") constinit const Alone vouched{};
constinit thread_local const Alone own{};

struct Has
{
  static constexpr int fine = 1;
  static constinit const Alone wrong; // expect: not-sync
};

auto locals() -> int
{
  static const Alone kept{}; // expect: not-sync
  const Alone mine{};
  return kept.next() + mine.next() + alone.next() + behind.take();
}
