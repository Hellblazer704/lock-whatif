// Programs the shim is tested on. Each prints a line that must be the same with and without it.
#include <pthread.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace {

std::mutex counter_lock;
long counter = 0;

void count(int threads, int times) {
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; ++t)
    ts.emplace_back([=] {
      for (int i = 0; i < times; ++i) {
        std::lock_guard g(counter_lock);
        ++counter;
      }
    });
  for (auto& t : ts) t.join();
}

int counting() {
  count(4, 200000);  // enough to fill the 65536-event buffer several times over
  std::printf("counter %ld\n", counter);
  return 0;
}

int pipeline() {
  std::mutex m;
  std::condition_variable cv;
  std::deque<int> q;
  long sum = 0;
  std::vector<std::thread> consumers;
  for (int c = 0; c < 3; ++c)
    consumers.emplace_back([&] {
      for (;;) {
        std::unique_lock l(m);
        cv.wait(l, [&] { return !q.empty(); });
        const int v = q.front();
        q.pop_front();
        if (v < 0) return;
        sum += v;
      }
    });
  for (int i = 0; i < 20000; ++i) {
    std::lock_guard g(m);
    q.push_back(i);
    cv.notify_one();
  }
  for (int c = 0; c < 3; ++c) {
    std::lock_guard g(m);
    q.push_back(-1);
    cv.notify_all();
  }
  for (auto& t : consumers) t.join();
  std::printf("sum %ld\n", sum);
  return 0;
}

int timeouts() {
  std::mutex m;
  std::condition_variable cv;
  std::unique_lock l(m);
  const bool timed_out = cv.wait_for(l, std::chrono::milliseconds(20)) == std::cv_status::timeout;
  std::timed_mutex tm;
  tm.lock();
  bool got = true;
  std::thread([&] { got = tm.try_lock_for(std::chrono::milliseconds(10)); }).join();
  tm.unlock();
  std::printf("timeout %d got %d\n", timed_out, got);
  return 0;
}

int forking() {
  count(2, 1000);
  const pid_t pid = fork();
  if (pid == 0) {
    count(2, 1000);  // must neither crash nor write into the parent's trace
    _exit(counter == 4000 ? 7 : 1);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  count(2, 1000);
  std::printf("child %d counter %ld\n", WEXITSTATUS(status), counter);
  return 0;
}

int nesting() {  // more locks held at once than the event buffer has room for
  constexpr int kLocks = 100000;
  auto locks = std::make_unique<std::mutex[]>(kLocks);
  for (int i = 0; i < kLocks; ++i) locks[i].lock();
  for (int i = kLocks; i-- > 0;) locks[i].unlock();
  std::printf("nested %d\n", kLocks);
  return 0;
}

int errors() {
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
  pthread_mutex_t m;
  pthread_mutex_init(&m, &a);
  const int first = pthread_mutex_lock(&m), again = pthread_mutex_lock(&m);
  const int unlock = pthread_mutex_unlock(&m), extra = pthread_mutex_unlock(&m);
  std::printf("%s | %s | %s | %s\n", strerror(first), strerror(again), strerror(unlock), strerror(extra));
  return 0;
}

int readers() {
  std::shared_mutex m;
  std::vector<std::thread> ts;
  long value = 0;
  std::atomic<long> seen{0};
  for (int t = 0; t < 4; ++t)
    ts.emplace_back([&, t] {
      for (int i = 0; i < 5000; ++i) {
        if (t == 0) {
          std::unique_lock l(m);
          ++value;
        } else {
          std::shared_lock l(m);
          seen += value >= 0;
        }
      }
    });
  for (auto& t : ts) t.join();
  std::printf("value %ld seen %ld\n", value, seen.load());
  return 0;
}

int abandoned() {  // the process exits while other threads still take locks
  for (int t = 0; t < 3; ++t)
    std::thread([] {
      for (;;) {
        std::lock_guard g(counter_lock);
        ++counter;
      }
    }).detach();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::printf("leaving\n");
  std::fflush(stdout);
  _exit(3);
}

int many_threads() {
  std::atomic<int> ran{0};
  for (int round = 0; round < 50; ++round) {
    std::vector<std::thread> ts;
    for (int t = 0; t < 10; ++t)
      ts.emplace_back([&] {
        std::lock_guard g(counter_lock);
        ++ran;
      });
    for (auto& t : ts) t.join();
  }
  std::printf("ran %d\n", ran.load());
  return 0;
}

struct { const char* name; int (*run)(); } const kModes[] = {
    {"counting", counting}, {"pipeline", pipeline}, {"timeouts", timeouts}, {"forking", forking},
    {"nesting", nesting},   {"errors", errors},     {"readers", readers},   {"abandoned", abandoned},
    {"many-threads", many_threads}};

}  // namespace

int main(int argc, char** argv) {
  for (const auto& m : kModes)
    if (argc == 2 && std::strcmp(argv[1], m.name) == 0) return m.run();
  return 99;
}
