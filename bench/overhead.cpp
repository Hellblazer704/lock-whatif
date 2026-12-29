// Prints how much recording slows down a thread that takes an uncontended lock every so often.
// Usage: overhead ROUNDS_BETWEEN_LOCKS; prints ns per iteration.
#include <pthread.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 0;
  const long iterations = 200'000'000L / (rounds + 60);
  pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  std::uint64_t x = 1;
  const auto begin = std::chrono::steady_clock::now();
  for (long i = 0; i < iterations; ++i) {
    for (int r = 0; r < rounds; ++r) {
      x ^= x << 13; x ^= x >> 7; x ^= x << 17;
      asm volatile("" : "+r"(x));
    }
    pthread_mutex_lock(&m);
    ++x;
    pthread_mutex_unlock(&m);
  }
  const std::chrono::duration<double, std::nano> ns = std::chrono::steady_clock::now() - begin;
  std::printf("%.1f\n", ns.count() / static_cast<double>(iterations));
}
