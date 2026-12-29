// On-disk trace format shared by the preload shim (writer) and the analyzer (reader).
//
// A trace is a directory:
//   <pid>.meta          key=value text: clock calibration, shim cost, wake-up costs
//   <pid>.maps          copy of /proc/self/maps, used to symbolize offline
//   <pid>.<tid>.events  raw array of Event, one file per thread, in thread order
//   <pid>.<tid>.stacks  text: "<return address hex> <frame> <frame> ..." per lock call site
#pragma once

#include <cstdint>

namespace lockwhatif {

inline constexpr int kFormatVersion = 2;

enum class EventType : std::uint8_t {
  kThreadStart = 1,   // obj = sequence number of the matching kCreate, 0 for the main thread
  kThreadEnd,
  kCreate,            // obj = sequence number given to the child
  kJoinBegin,         // obj = sequence number of the joined thread
  kJoinEnd,
  kLock,              // exclusive acquisition without waiting; ts = after acquiring
  kLockBegin,         // the lock was busy; ts = before blocking
  kLockEnd,           // ts = after acquiring
  kUnlock,            // ts = before releasing (mutex or rwlock)
  kUnlockEnd,         // only written when the release was slow, i.e. it entered the kernel
  kReadLock,          // shared acquisition without waiting
  kReadLockBegin,
  kReadLockEnd,
  kCondWaitBegin,     // obj = mutex, released by the wait
  kCondWaitCond,      // obj = condition variable; always directly follows kCondWaitBegin
  kCondWaitEnd,       // obj = mutex, held again; site field = 1 if the wait timed out
  kCondSignal,        // obj = condition variable; ts = before the call
  kCondBroadcast,
  kSignalEnd,         // only written when the wake-up entered the kernel
  kBarrierBegin,      // obj = barrier
  kBarrierEnd,
  kCheckpoint,        // obj = thread CPU time in ns, site field = run-queue delay in ns
  kFlushBegin,        // the shim is writing its own buffer; the analyzer removes this time
  kFlushEnd,
  kDropped,           // obj = events lost because a write failed or the size limit was hit
  kTryLock,           // like kLock and kReadLock, but by a call that would not have waited
  kTryReadLock,
};

// 24 bytes. `meta` holds the type in the top byte and a 56-bit payload (usually the
// return address of the call) below it.
struct Event {
  std::uint64_t ts;
  std::uint64_t obj;
  std::uint64_t meta;

  EventType type() const { return static_cast<EventType>(meta >> 56); }
  std::uint64_t site() const { return meta & ((std::uint64_t{1} << 56) - 1); }
  static Event make(EventType t, std::uint64_t ts, std::uint64_t obj, std::uint64_t site) {
    return {ts, obj,
            (static_cast<std::uint64_t>(t) << 56) | (site & ((std::uint64_t{1} << 56) - 1))};
  }
};
static_assert(sizeof(Event) == 24);

}  // namespace lockwhatif
