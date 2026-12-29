#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "program.h"

namespace lockwhatif {

struct SimOptions {
  int cores = 0;                       // 0 = as recorded
  std::uint64_t seed = 1;              // picks wake-up latencies
  std::uint64_t slice_ns = 3'000'000;  // round-robin time slice when cores are scarce
  bool timeline = false;
};

struct Span {
  enum Kind : std::uint8_t { kHold, kWaitLock, kOffCpu };  // anything else: running
  std::uint32_t thread;
  Kind kind;
  std::uint32_t lock;
  std::uint64_t begin, end;
};

struct SimResult {
  bool finished = false;              // false: the replay got stuck
  std::string stuck;                  // why
  std::uint64_t total_ns = 0;
  std::uint64_t workers_ns = 0;       // first thread creation to last worker end
  std::vector<std::uint64_t> lock_wait_ns;
  std::vector<Span> spans;
};

SimResult simulate(const Program& program, const SimOptions& options);

}  // namespace lockwhatif
