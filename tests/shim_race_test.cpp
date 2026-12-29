// Built together with the shim under ThreadSanitizer: the shim's own shared state (thread list,
// join table, shutdown while threads still record) must be free of data races. The program
// itself shares only atomics, because TSan cannot see mutexes through the shim.
#include <pthread.h>

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
  static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  static std::atomic<long> n{0};
  for (int round = 0; round < 20; ++round) {
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
      ts.emplace_back([] {
        for (int i = 0; i < 2000; ++i) {
          pthread_mutex_lock(&m);
          n.fetch_add(1);
          pthread_mutex_unlock(&m);
        }
      });
    for (auto& t : ts) t.join();
  }
  static std::atomic<bool> go{true};
  for (int t = 0; t < 3; ++t)
    std::thread([] {
      while (go) {
        pthread_mutex_lock(&m);
        n.fetch_add(1);
        pthread_mutex_unlock(&m);
      }
    }).detach();
  while (n < 330000) std::this_thread::yield();
  std::printf("done\n");
  return 0;  // the detached threads are still running
}
