// The replayable form of a trace: per thread, the work it did and how it synchronized, with
// all waiting removed. Waiting is what the simulator computes.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lockwhatif {

enum class OpKind : std::uint8_t {
  kCompute,    // ns of CPU work
  kDelay,      // ns off the CPU for reasons the trace does not explain (sleep, I/O)
  kLock,       // id = lock, arg = kAcquiredByTry if a trylock call got it
  kReadLock,   // likewise
  kUnlock,     // id = lock
  kWait,       // id = lock released while waiting, arg = signal that ended the wait
  kSignal,     // id = signal
  kCreate,     // id = thread, ns = start-up latency
  kJoin,       // id = thread
  kBarrier,    // id = barrier generation
};

struct Op {
  OpKind kind;
  std::uint32_t id = 0;
  std::uint32_t arg = 0;
  std::uint64_t ns = 0;
};

inline constexpr std::uint32_t kAcquiredByTry = 1;

struct LockInfo {
  std::uint64_t address = 0;
  std::string name;              // symbol or call site; filled by the symbolizer
  std::uint32_t group = 0;       // locks with the same name share a group
  std::uint64_t acquisitions = 0;
  std::uint64_t contended = 0;
  std::uint64_t wait_ns = 0;     // as recorded
  std::uint64_t hold_ns = 0;     // as recorded
  bool has_condvar = false;
  std::uint64_t top_site = 0;    // most frequent acquiring return address
};

// What the kernel charges for blocking and waking on this machine.
struct WakeCosts {
  std::uint64_t retry_ns = 600;                // a futex wait that finds the lock free again
  std::uint64_t empty_wake_ns = 600;           // a wake-up call that finds nobody asleep
  std::uint64_t wake_call_ns = 2500;           // CPU time the releasing thread spends waking
  std::vector<std::uint64_t> latency_ns;       // sorted samples: release to running

  // Replaces these calibrated costs with ones seen in the trace, where there are enough.
  void refine(const std::vector<std::uint64_t>& releases,
              const std::vector<std::uint64_t>& short_waits,
              std::vector<std::uint64_t> latencies);
};

struct Program {
  std::vector<std::vector<Op>> threads;        // threads[0] is the main thread
  std::vector<bool> started_by_create;         // false: runnable from start_ns[i]
  std::vector<std::uint64_t> start_ns;
  std::vector<LockInfo> locks;
  std::vector<std::string> groups;             // group names
  std::uint32_t signals = 0;
  std::vector<std::uint32_t> barrier_sizes;    // per generation
  WakeCosts costs;
  int cpus = 1;
  std::string exe;

  // Quality indicators, always shown next to a prediction.
  std::uint64_t recorded_ns = 0;               // first to last event of the whole process
  std::uint64_t recorded_workers_ns = 0;       // first thread creation to last worker end
  std::uint64_t compute_ns = 0;
  std::uint64_t hook_ns = 0;                   // time the recorder itself took, estimated
  std::uint64_t unexplained_ns = 0;            // off-CPU time with no recorded cause
  std::uint64_t events = 0;
  std::uint64_t dropped = 0;
  std::uint64_t unmatched_waits = 0;           // condvar waits with no visible waker
};

}  // namespace lockwhatif
