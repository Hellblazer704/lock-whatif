// Small programs with one known lock problem each. Every one has a `before` and an `after`
// variant that do the same work, so the measured speedup is the effect of one lock change.
//
//   lwi-workloads <name> <before|after>
//   lwi-workloads random:<seed> <before|after|describe>
//
// "Work" is a hash loop calibrated by iteration count, not by time, so both variants execute
// the same instructions.
#include <pthread.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

std::uint64_t spin(std::uint64_t seed, int rounds) {
  std::uint64_t x = seed | 1;
  for (int i = 0; i < rounds; ++i) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    x *= 0x2545F4914F6CDD1Dull;
    asm volatile("" : "+r"(x));
  }
  return x;
}
constexpr int kUs = 420;  // rounds; roughly one microsecond on a 2-3 GHz core

std::atomic<std::uint64_t> sink{0};

template <typename F>
void parallel(int threads, F f) {
  std::vector<std::thread> ts;
  for (int i = 0; i < threads; ++i) ts.emplace_back([&f, i] { f(i); });
  for (auto& t : ts) t.join();
}

struct alignas(64) PaddedMutex {
  std::mutex m;
};

// 1. One mutex around a cache; the fix gives each of 16 shards its own.
PaddedMutex cache_locks[16];
void cache(bool after) {
  static std::unordered_map<std::uint64_t, std::uint64_t> maps[16];
  for (std::uint64_t k = 0; k < 64000; ++k) maps[k % 16][k] = k;
  parallel(4, [&](int id) {
    std::uint64_t r = 88172645463325252ull + static_cast<std::uint64_t>(id), sum = 0;
    for (int i = 0; i < 15000; ++i) {
      r = spin(r, 1);
      const std::uint64_t key = (r >> 20) % 64000;
      {
        std::lock_guard g(cache_locks[after ? key % 16 : 0].m);
        sum += maps[key % 16][key];
        sum += spin(sum, 3 * kUs);
      }
      sum += spin(sum, 4 * kUs);
    }
    sink += sum;
  });
}

// 2. A logger that formats its line while holding the lock; the fix formats first.
std::mutex log_lock;
void logger(bool after) {
  static std::string buffer;
  parallel(4, [&](int id) {
    std::uint64_t sum = static_cast<std::uint64_t>(id);
    for (int i = 0; i < 10000; ++i) {
      sum += spin(sum, 6 * kUs);
      char line[128];
      if (after) std::snprintf(line, sizeof line, "%d %d %llx", id, i, (unsigned long long)spin(sum, 5 * kUs));
      std::lock_guard g(log_lock);
      if (!after) std::snprintf(line, sizeof line, "%d %d %llx", id, i, (unsigned long long)spin(sum, 5 * kUs));
      if (buffer.size() > 1 << 20) buffer.clear();
      buffer += line;
    }
    sink += sum;
  });
}

// 3. A bounded queue whose consumers parse the item before letting go of the queue lock; the
//    fix parses afterwards. Uses condition variables.
std::mutex queue_lock;
void queue(bool after) {
  std::condition_variable not_empty, not_full;
  std::deque<std::uint64_t> q;
  constexpr int kItems = 40000;
  int taken = 0;
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kItems; ++i) {
      std::uint64_t v = spin(i, 2 * kUs);
      std::unique_lock l(queue_lock);
      not_full.wait(l, [&] { return q.size() < 64; });
      q.push_back(v);
      l.unlock();
      not_empty.notify_one();
    }
  });
  parallel(3, [&](int) {
    std::uint64_t sum = 0;
    for (;;) {
      std::unique_lock l(queue_lock);
      not_empty.wait(l, [&] { return !q.empty() || taken == kItems; });
      if (q.empty()) break;
      std::uint64_t v = q.front();
      q.pop_front();
      if (++taken == kItems) not_empty.notify_all();
      if (!after) v = spin(v, 6 * kUs);
      l.unlock();
      not_full.notify_one();
      if (after) v = spin(v, 6 * kUs);
      sum += spin(v, 6 * kUs);
    }
    sink += sum;
  });
  producer.join();
}

// 4. Bank transfers under one lock; the fix has a lock per account and takes two in order.
PaddedMutex account_locks[64];
void bank(bool after) {
  static std::int64_t balance[64];
  parallel(4, [&](int id) {
    std::uint64_t r = 0x9e3779b97f4a7c15ull * static_cast<std::uint64_t>(id + 1), sum = 0;
    for (int i = 0; i < 20000; ++i) {
      r = spin(r, 1);
      std::size_t a = (r >> 8) % 64, b = (r >> 30) % 64;
      if (a == b) b = (b + 1) % 64;
      if (a > b) std::swap(a, b);
      auto work = [&] {
        balance[a] -= 1;
        balance[b] += 1;
        sum += spin(r, 2 * kUs);
      };
      if (after) {
        std::scoped_lock g(account_locks[a].m, account_locks[b].m);
        work();
      } else {
        std::lock_guard g(account_locks[0].m);
        work();
      }
      sum += spin(sum, 2 * kUs);
    }
    sink += sum;
  });
}

// 5. Phases that end in a reduction under a lock and a barrier. The fix makes the reduction
//    five times cheaper, but uneven phase work limits what that can bring.
std::mutex reduce_lock;
void phases(bool after) {
  pthread_barrier_t barrier;
  pthread_barrier_init(&barrier, nullptr, 4);
  std::uint64_t total = 0;
  parallel(4, [&](int id) {
    std::uint64_t sum = static_cast<std::uint64_t>(id);
    for (int p = 0; p < 1200; ++p) {
      sum += spin(sum, (100 + 40 * ((id + p) % 4)) * kUs);
      {
        std::lock_guard g(reduce_lock);
        total += spin(sum, (after ? 10 : 50) * kUs);
      }
      pthread_barrier_wait(&barrier);
    }
  });
  pthread_barrier_destroy(&barrier);
  sink += total;
}

// 6. The lock everybody waits for is not the one that matters: four background threads queue up
//    on `stats_lock`, but the program ends when two others are done, and those are held back by
//    `index_lock`. The fix does most of the indexing after unlocking. Built to have this shape;
//    it shows the mechanism, not how common it is.
std::mutex stats_lock, index_lock;
void decoy(bool after) {
  parallel(6, [&](int id) {
    std::uint64_t sum = static_cast<std::uint64_t>(id);
    if (id < 2) {
      for (int i = 0; i < 6000; ++i) {
        {
          std::lock_guard g(index_lock);
          sum += spin(sum, (after ? 4 : 40) * kUs);
        }
        sum += spin(sum, (after ? 46 : 10) * kUs);
      }
    } else {
      for (int i = 0; i < 720; ++i) {
        std::lock_guard g(stats_lock);
        sum += spin(sum, 100 * kUs);
      }
    }
    sink += sum;
  });
}

// 7. More threads than cores, very short critical sections; the fix uses 8 stripes.
PaddedMutex stripes[8];
void stripes8(bool after) {
  static std::uint64_t counters[8][8];
  parallel(8, [&](int id) {
    std::uint64_t r = static_cast<std::uint64_t>(id) + 12345, sum = 0;
    for (int i = 0; i < 60000; ++i) {
      r = spin(r, 1);
      const std::size_t s = (r >> 33) % 8;
      {
        std::lock_guard g(stripes[after ? s : 0].m);
        ++counters[s][0];
        sum += spin(r, kUs / 4);
      }
      sum += spin(sum, 2 * kUs);
    }
    sink += sum;
  });
}

// 8. A blocking call under a lock (a 200 us sleep standing in for a disk or network write); the
//    fix does it after unlocking.
std::mutex flush_lock;
void blocking(bool after) {
  parallel(4, [&](int id) {
    std::uint64_t sum = static_cast<std::uint64_t>(id);
    for (int i = 0; i < 600; ++i) {
      sum += spin(sum, 300 * kUs);
      {
        std::lock_guard g(flush_lock);
        sum += spin(sum, 5 * kUs);
        if (!after) std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
      if (after) std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    sink += sum;
  });
}

// Random programs, for checking predictions on something nobody tuned the model for. The seed
// decides the number of threads and locks, how long each lock is held, how much work lies
// between, and which fix `after` applies to the first lock: 8 stripes, or 80% of the work done
// after unlocking.
PaddedMutex random_target[8], random_other[2];
struct RandomPlan {
  int threads, others;
  double hold[3], gap;  // microseconds
  bool split;
  int iterations;
};
RandomPlan plan(std::uint64_t seed) {
  std::uint64_t r = spin(seed * 0x9e3779b97f4a7c15ull, 8);
  auto uniform = [&] {
    r = spin(r, 1);
    return static_cast<double>(r >> 11) / 9007199254740992.0;
  };
  auto between = [&](double low, double high) { return low * std::pow(high / low, uniform()); };
  RandomPlan p{};
  p.threads = 2 + static_cast<int>(uniform() * 7);
  p.others = static_cast<int>(uniform() * 3);
  double per_iteration = 0;
  for (double& h : p.hold) h = between(0.3, 60);
  p.gap = between(1, 100);
  p.split = uniform() < 0.5;
  per_iteration = p.gap + p.hold[0];
  for (int i = 0; i < p.others; ++i) per_iteration += p.hold[i + 1];
  // About 0.6 s of CPU time in total.
  p.iterations = static_cast<int>(600000 / per_iteration / p.threads);
  return p;
}
void random_program(std::uint64_t seed, bool after) {
  const RandomPlan p = plan(seed);
  parallel(p.threads, [&](int id) {
    std::uint64_t r = seed * 31 + static_cast<std::uint64_t>(id) + 1, sum = 0;
    auto work = [&](double us) { sum += spin(sum, static_cast<int>(us * kUs)); };
    for (int i = 0; i < p.iterations; ++i) {
      r = spin(r, 1);
      const double jitter = 0.5 + static_cast<double>(r >> 11) / 9007199254740992.0;
      const double out = after && !p.split ? 0.8 : 0;
      {
        std::lock_guard g(random_target[after && p.split ? (r >> 5) % 8 : 0].m);
        work(p.hold[0] * jitter * (1 - out));
      }
      if (out > 0) work(p.hold[0] * jitter * out);
      work(p.gap * jitter);
      for (int o = 0; o < p.others; ++o) {
        std::lock_guard g(random_other[o].m);
        work(p.hold[o + 1] * jitter);
      }
    }
    sink += sum;
  });
}

struct Entry {
  const char* name;
  void (*run)(bool);
};
constexpr Entry kEntries[] = {{"cache", cache},   {"logger", logger},     {"queue", queue},
                              {"bank", bank},     {"phases", phases},     {"decoy", decoy},
                              {"stripes", stripes8}, {"blocking", blocking}};

}  // namespace

int main(int argc, char** argv) {
  if (argc == 3) {
    const bool after = std::strcmp(argv[2], "after") == 0;
    if (std::strncmp(argv[1], "random:", 7) == 0) {
      const std::uint64_t seed = std::strtoull(argv[1] + 7, nullptr, 10);
      if (std::strcmp(argv[2], "describe") == 0) {
        const RandomPlan p = plan(seed);
        std::printf("%d %d %.2f %.2f %s\n", p.threads, p.others, p.hold[0], p.gap, p.split ? "split" : "move-out");
      } else {
        random_program(seed, after);
      }
      return 0;
    }
    for (const Entry& e : kEntries) {
      if (std::strcmp(argv[1], e.name) != 0) continue;
      e.run(after);
      return sink.load() == 42 ? 3 : 0;  // keeps the work observable
    }
  }
  std::fprintf(stderr, "usage: %s <name> <before|after>\nnames:", argv[0]);
  for (const Entry& e : kEntries) std::fprintf(stderr, " %s", e.name);
  std::fprintf(stderr, "\n");
  return 2;
}
