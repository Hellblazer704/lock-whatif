#pragma once

#include <time.h>

#include <cstdint>

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace lockwhatif {

inline std::uint64_t mono_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

inline std::uint64_t thread_cpu_ns() {
  timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

// Cheap timestamp. Ticks are converted to ns with calibration pairs stored in the trace.
// `use_tsc` is false when the kernel itself does not trust the TSC as a clock source.
inline std::uint64_t ticks(bool use_tsc) {
#if defined(__x86_64__)
  if (use_tsc) {
    unsigned aux;
    return __rdtscp(&aux);
  }
#endif
  (void)use_tsc;
  return mono_ns();
}

}  // namespace lockwhatif
