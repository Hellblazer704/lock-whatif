// LD_PRELOAD shim: records pthread synchronization events into per-thread buffers.
//
// Rules inside a hook:
//   * no heap allocation and no locks, because the program may hold any lock already;
//   * errno is preserved, because pthread functions do not set it;
//   * a thread writes only its own buffer. Buffers are drained by their owner, preferably
//     when it holds no lock, so that the disk write does not stretch a critical section.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>

#include "../common/clock.h"
#include "../common/trace_format.h"

using lockwhatif::Event;
using lockwhatif::EventType;

#define EXPORT extern "C" __attribute__((visibility("default")))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

namespace {

constexpr std::size_t kBufferEvents = 1 << 16;
// Start draining at 3/4 when no lock is held; drain unconditionally when full.
constexpr std::size_t kSoftLimit = kBufferEvents - kBufferEvents / 4;
constexpr std::uint64_t kCheckpointNs = 500'000;
constexpr std::uint64_t kSlowReleaseNs = 200;  // a release this slow made a futex call
constexpr int kMaxFrames = 24;
constexpr int kSiteSlots = 256;

struct Real {
  int (*mutex_lock)(pthread_mutex_t*);
  int (*mutex_trylock)(pthread_mutex_t*);
  int (*mutex_timedlock)(pthread_mutex_t*, const timespec*);
  int (*mutex_clocklock)(pthread_mutex_t*, clockid_t, const timespec*);
  int (*mutex_unlock)(pthread_mutex_t*);
  int (*rd)(pthread_rwlock_t*);
  int (*tryrd)(pthread_rwlock_t*);
  int (*wr)(pthread_rwlock_t*);
  int (*trywr)(pthread_rwlock_t*);
  int (*rwunlock)(pthread_rwlock_t*);
  int (*cond_wait)(pthread_cond_t*, pthread_mutex_t*);
  int (*cond_timedwait)(pthread_cond_t*, pthread_mutex_t*, const timespec*);
  int (*cond_clockwait)(pthread_cond_t*, pthread_mutex_t*, clockid_t, const timespec*);
  int (*cond_signal)(pthread_cond_t*);
  int (*cond_broadcast)(pthread_cond_t*);
  int (*barrier_wait)(pthread_barrier_t*);
  int (*create)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
  int (*join)(pthread_t, void**);
  int (*detach)(pthread_t);
  void (*exit_now)(int);
};
Real real;
std::atomic<bool> resolved{false};

struct ThreadState {
  Event* buffer;
  std::atomic<std::size_t> count;
  int events_fd;
  int stacks_fd;
  int schedstat_fd;
  int held;             // locks currently held, to choose a good moment to drain
  bool busy;            // set while inside shim code that could re-enter
  std::uint64_t last_checkpoint;
  std::uint64_t dropped;
  std::uint64_t written;
  std::uint64_t sites[kSiteSlots];
  std::atomic<bool> finished;
  std::atomic<bool> draining;
  ThreadState* next;
};

__thread ThreadState* self __attribute__((tls_model("initial-exec")));
__thread bool in_setup __attribute__((tls_model("initial-exec")));

std::atomic<ThreadState*> all_threads{nullptr};
std::atomic<bool> recording{false};
std::atomic<std::uint64_t> next_thread_seq{1};
std::atomic<std::uint64_t> total_written{0};
std::uint64_t max_bytes = 4ull << 30;
bool use_tsc = false;
bool want_stacks = true;
std::uint64_t checkpoint_ticks = kCheckpointNs;
std::uint64_t slow_release_ticks = kSlowReleaseNs;
std::uint64_t cal_ticks0, cal_ns0;
std::uint64_t hook_cost_ticks;
char out_dir[PATH_MAX];
pthread_key_t exit_key;

inline std::uint64_t now() { return lockwhatif::ticks(use_tsc); }

template <typename T>
void resolve(T& fn, const char* name, const char* version = nullptr) {
  void* p = nullptr;
  // dlsym may return the obsolete GLIBC_2.2.5 condition variables on x86-64, which use a
  // different pthread_cond_t layout. Ask for the current version first.
  if (version != nullptr) p = dlvsym(RTLD_NEXT, name, version);
  if (p == nullptr) p = dlsym(RTLD_NEXT, name);
  memcpy(&fn, &p, sizeof(p));
}

void resolve_all() {
  if (resolved.load(std::memory_order_acquire)) return;
  resolve(real.mutex_lock, "pthread_mutex_lock");
  resolve(real.mutex_trylock, "pthread_mutex_trylock");
  resolve(real.mutex_timedlock, "pthread_mutex_timedlock");
  resolve(real.mutex_clocklock, "pthread_mutex_clocklock");
  resolve(real.mutex_unlock, "pthread_mutex_unlock");
  resolve(real.rd, "pthread_rwlock_rdlock");
  resolve(real.tryrd, "pthread_rwlock_tryrdlock");
  resolve(real.wr, "pthread_rwlock_wrlock");
  resolve(real.trywr, "pthread_rwlock_trywrlock");
  resolve(real.rwunlock, "pthread_rwlock_unlock");
  resolve(real.cond_wait, "pthread_cond_wait", "GLIBC_2.3.2");
  resolve(real.cond_timedwait, "pthread_cond_timedwait", "GLIBC_2.3.2");
  resolve(real.cond_clockwait, "pthread_cond_clockwait");
  resolve(real.cond_signal, "pthread_cond_signal", "GLIBC_2.3.2");
  resolve(real.cond_broadcast, "pthread_cond_broadcast", "GLIBC_2.3.2");
  resolve(real.barrier_wait, "pthread_barrier_wait");
  resolve(real.create, "pthread_create");
  resolve(real.join, "pthread_join");
  resolve(real.detach, "pthread_detach");
  resolve(real.exit_now, "_exit");
  resolved.store(true, std::memory_order_release);
}
#define ENSURE_REAL() \
  if (UNLIKELY(!resolved.load(std::memory_order_acquire))) resolve_all()

int thread_id() { return static_cast<int>(syscall(SYS_gettid)); }

bool write_all(int fd, const void* data, std::size_t n) {
  const char* p = static_cast<const char*>(data);
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    p += w;
    n -= static_cast<std::size_t>(w);
  }
  return true;
}

inline void push(ThreadState* t, const Event& e) {
  std::size_t n = t->count.load(std::memory_order_relaxed);
  t->buffer[n] = e;
  t->count.store(n + 1, std::memory_order_release);
}

void drain(ThreadState* t) {
  std::size_t n = t->count.load(std::memory_order_acquire);
  if (n == 0) return;
  const std::size_t bytes = n * sizeof(Event);
  bool ok = t->events_fd >= 0 &&
            total_written.fetch_add(bytes, std::memory_order_relaxed) + bytes <= max_bytes &&
            write_all(t->events_fd, t->buffer, bytes);
  if (ok) {
    t->written += n;
  } else {
    t->dropped += n;
  }
  t->count.store(0, std::memory_order_release);
}

// Makes room for at least 8 events. The time spent is bracketed by flush events.
inline void maybe_drain(ThreadState* t) {
  std::size_t n = t->count.load(std::memory_order_relaxed);
  if (LIKELY(n < kSoftLimit)) return;
  if (t->held > 0 && n < kBufferEvents - 16) return;
  // The buffer must not be recycled while finish_process() writes it out. Either this thread
  // sees that recording has stopped, or finish_process() sees the flag and waits.
  t->draining.store(true);
  if (!recording.load()) {
    t->draining.store(false);
    return;
  }
  int saved = errno;
  std::uint64_t begin = now();
  drain(t);
  t->draining.store(false);
  push(t, Event::make(EventType::kFlushBegin, begin, 0, 0));
  push(t, Event::make(EventType::kFlushEnd, now(), 0, 0));
  errno = saved;
}

std::uint64_t run_queue_delay(ThreadState* t) {
  if (t->schedstat_fd < 0) return 0;
  char buf[96];
  ssize_t n = pread(t->schedstat_fd, buf, sizeof(buf) - 1, 0);
  if (n <= 0) return 0;
  buf[n] = 0;
  const char* p = strchr(buf, ' ');
  return p != nullptr ? strtoull(p + 1, nullptr, 10) : 0;
}

void checkpoint(ThreadState* t, std::uint64_t ts) {
  int saved = errno;
  push(t, Event::make(EventType::kCheckpoint, ts, lockwhatif::thread_cpu_ns(),
                      run_queue_delay(t)));
  t->last_checkpoint = ts;
  errno = saved;
}

inline void maybe_checkpoint(ThreadState* t, std::uint64_t ts) {
  if (UNLIKELY(ts - t->last_checkpoint > checkpoint_ticks)) checkpoint(t, ts);
}

// Remembers the full stack once per call site and thread, so inlined and templated wrappers
// such as std::lock_guard can be skipped when the lock is named.
void note_site(ThreadState* t, void* ra) {
  if (!want_stacks) return;
  std::uint64_t key = reinterpret_cast<std::uint64_t>(ra);
  std::size_t slot = (key * 0x9e3779b97f4a7c15ull) >> 56;
  static_assert(kSiteSlots == 256);
  if (LIKELY(t->sites[slot] == key)) return;
  t->sites[slot] = key;
  if (t->stacks_fd < 0) return;
  int saved = errno;
  void* frames[kMaxFrames];
  t->busy = true;
  int n = backtrace(frames, kMaxFrames);
  t->busy = false;
  int first = 0;
  while (first < n && frames[first] != ra) ++first;
  char line[kMaxFrames * 19 + 32];
  int len = snprintf(line, sizeof(line), "%lx", static_cast<unsigned long>(key));
  for (int i = first; i < n; ++i) {
    len += snprintf(line + len, sizeof(line) - static_cast<std::size_t>(len), " %lx",
                    reinterpret_cast<unsigned long>(frames[i]));
  }
  line[len++] = '\n';
  write_all(t->stacks_fd, line, static_cast<std::size_t>(len));
  errno = saved;
}

int open_out(const char* suffix, int tid) {
  char path[PATH_MAX + 64];
  if (tid > 0) {
    snprintf(path, sizeof(path), "%s/%d.%d.%s", out_dir, getpid(), tid, suffix);
  } else {
    snprintf(path, sizeof(path), "%s/%d.%s", out_dir, getpid(), suffix);
  }
  return open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
}

void start_thread(std::uint64_t seq) {
  if (!recording.load(std::memory_order_acquire) || self != nullptr) return;
  in_setup = true;
  const std::size_t size = sizeof(ThreadState) + kBufferEvents * sizeof(Event);
  void* mem = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
  if (mem == MAP_FAILED) {
    in_setup = false;
    return;
  }
  auto* t = static_cast<ThreadState*>(mem);
  t->buffer = reinterpret_cast<Event*>(t + 1);
  int tid = thread_id();
  t->events_fd = open_out("events", tid);
  t->stacks_fd = open_out("stacks", tid);
  t->schedstat_fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
  ThreadState* head = all_threads.load(std::memory_order_relaxed);
  do {
    t->next = head;
  } while (!all_threads.compare_exchange_weak(head, t, std::memory_order_acq_rel));
  std::uint64_t ts = now();
  push(t, Event::make(EventType::kThreadStart, ts, seq, 0));
  checkpoint(t, ts);
  self = t;
  pthread_setspecific(exit_key, t);
  in_setup = false;
}

void close_fds(ThreadState* t) {
  if (t->events_fd >= 0) close(t->events_fd);
  if (t->stacks_fd >= 0) close(t->stacks_fd);
  if (t->schedstat_fd >= 0) close(t->schedstat_fd);
  t->events_fd = t->stacks_fd = t->schedstat_fd = -1;
}

void write_dropped(ThreadState* t) {
  if (t->dropped == 0 || t->events_fd < 0) return;
  Event e = Event::make(EventType::kDropped, now(), t->dropped, 0);
  write_all(t->events_fd, &e, sizeof(e));
}

// Runs as a pthread key destructor. Other destructors may still take locks after this; they
// are not recorded.
void end_thread(void* arg) {
  auto* t = static_cast<ThreadState*>(arg);
  if (!recording.load(std::memory_order_acquire)) return;
  self = nullptr;
  in_setup = true;
  std::uint64_t ts = now();
  checkpoint(t, ts);
  push(t, Event::make(EventType::kThreadEnd, ts, 0, 0));
  drain(t);
  write_dropped(t);
  close_fds(t);
  t->finished.store(true, std::memory_order_release);
  // The buffer pages are returned; the header stays because the list still links to it.
  auto page = static_cast<std::uintptr_t>(sysconf(_SC_PAGESIZE));
  auto from = (reinterpret_cast<std::uintptr_t>(t->buffer) + page - 1) & ~(page - 1);
  auto to = reinterpret_cast<std::uintptr_t>(t->buffer + kBufferEvents);
  madvise(reinterpret_cast<void*>(from), to - from, MADV_DONTNEED);
}

void copy_maps() {
  int in = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  int out = open_out("maps", 0);
  if (in >= 0 && out >= 0) {
    char buf[4096];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
      if (!write_all(out, buf, static_cast<std::size_t>(n))) break;
    }
  }
  if (in >= 0) close(in);
  if (out >= 0) close(out);
}

void write_meta() {
  int fd = open_out("meta", 0);
  if (fd < 0) return;
  char exe[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  exe[n > 0 ? n : 0] = 0;
  char buf[PATH_MAX + 512];
  int len = snprintf(buf, sizeof(buf),
                     "version=%d\nexe=%s\ncpus=%ld\nticks0=%llu\nns0=%llu\nticks1=%llu\n"
                     "ns1=%llu\nhook_cost_ticks=%llu\nschedstat=%d\n",
                     lockwhatif::kFormatVersion, exe, sysconf(_SC_NPROCESSORS_ONLN),
                     static_cast<unsigned long long>(cal_ticks0),
                     static_cast<unsigned long long>(cal_ns0),
                     static_cast<unsigned long long>(now()),
                     static_cast<unsigned long long>(lockwhatif::mono_ns()),
                     static_cast<unsigned long long>(hook_cost_ticks),
                     access("/proc/thread-self/schedstat", R_OK) == 0 ? 1 : 0);
  write_all(fd, buf, static_cast<std::size_t>(len));
  close(fd);
}

void finish_process() {
  if (!recording.exchange(false)) return;
  int saved = errno;
  std::uint64_t ts = now();
  ThreadState* me = self;
  if (me != nullptr) {
    checkpoint(me, ts);
    push(me, Event::make(EventType::kThreadEnd, ts, 0, 0));
  }
  // Threads that are still alive have stopped recording, apart from a hook that is already
  // past its check; that hook can at most append beyond the count read here.
  for (ThreadState* t = all_threads.load(std::memory_order_acquire); t != nullptr; t = t->next) {
    if (t->finished.load(std::memory_order_acquire)) continue;
    for (int i = 0; i < 1000 && t->draining.load(); ++i) usleep(100);
    std::size_t n = t->count.load(std::memory_order_acquire);
    if (t->events_fd >= 0 && n > 0 && !write_all(t->events_fd, t->buffer, n * sizeof(Event))) {
      t->dropped += n;
    }
    write_dropped(t);
  }
  copy_maps();
  write_meta();
  errno = saved;
}

void after_fork_child() {
  // The child has one thread and shares the parent's files: stop recording in it.
  recording.store(false, std::memory_order_release);
  if (self != nullptr) close_fds(self);
  self = nullptr;
}

inline ThreadState* active() {
  ThreadState* t = self;
  if (UNLIKELY(t == nullptr)) {
    if (!recording.load(std::memory_order_relaxed) || in_setup) return nullptr;
    // A thread that was not created through pthread_create, or that predates the shim.
    int saved = errno;
    start_thread(0);
    errno = saved;
    t = self;
    if (t == nullptr) return nullptr;
  }
  if (UNLIKELY(t->busy || !recording.load(std::memory_order_relaxed))) return nullptr;
  return t;
}

inline std::uint64_t addr(const void* p) { return reinterpret_cast<std::uint64_t>(p); }

inline void acquired(ThreadState* t, EventType type, void* obj, void* ra) {
  // Only reachable when a thread takes tens of thousands of locks without releasing one.
  if (UNLIKELY(t->count.load(std::memory_order_relaxed) >= kBufferEvents - 16)) maybe_drain(t);
  std::uint64_t ts = now();
  push(t, Event::make(type, ts, addr(obj), addr(ra)));
  ++t->held;
}

inline void about_to_block(ThreadState* t, EventType type, void* obj, void* ra) {
  std::uint64_t ts = now();
  maybe_checkpoint(t, ts);
  push(t, Event::make(type, ts, addr(obj), addr(ra)));
}

template <typename Unlock>
inline int release(ThreadState* t, void* obj, void* ra, Unlock unlock) {
  std::uint64_t ts = now();
  push(t, Event::make(EventType::kUnlock, ts, addr(obj), addr(ra)));
  int rc = unlock();
  std::uint64_t after = now();
  if (after - ts > slow_release_ticks) {
    push(t, Event::make(EventType::kUnlockEnd, after, addr(obj), 0));
  }
  if (t->held > 0) --t->held;
  // A checkpoint costs two system calls, so take it outside the critical section.
  if (t->held == 0) maybe_checkpoint(t, after);
  maybe_drain(t);
  return rc;
}

template <typename Wake>
inline int wake(EventType type, pthread_cond_t* c, void* ra, Wake call) {
  ThreadState* t = active();
  if (t == nullptr) return call();
  maybe_drain(t);
  std::uint64_t ts = now();
  push(t, Event::make(type, ts, addr(c), addr(ra)));
  int rc = call();
  std::uint64_t after = now();
  if (after - ts > slow_release_ticks) {
    push(t, Event::make(EventType::kSignalEnd, after, addr(c), 0));
  }
  return rc;
}

template <typename Wait>
inline int wait_on(pthread_cond_t* c, pthread_mutex_t* m, void* ra, Wait call) {
  ThreadState* t = active();
  if (t == nullptr) return call();
  maybe_drain(t);
  std::uint64_t ts = now();
  maybe_checkpoint(t, ts);
  push(t, Event::make(EventType::kCondWaitBegin, ts, addr(m), addr(ra)));
  push(t, Event::make(EventType::kCondWaitCond, ts, addr(c), 0));
  int rc = call();
  ts = now();
  push(t, Event::make(EventType::kCondWaitEnd, ts, addr(m), rc == ETIMEDOUT ? 1 : 0));
  maybe_checkpoint(t, ts);
  return rc;
}

struct StartArgs {
  void* (*fn)(void*);
  void* arg;
  std::uint64_t seq;
};

// pthread_t -> sequence number, so a join can name the thread it waits for. Fixed-size open
// addressing; a full table only loses the join edge, which the analyzer reports.
constexpr std::size_t kJoinSlots = 1 << 14;
struct JoinSlot {
  std::atomic<std::uint64_t> handle;
  std::atomic<std::uint64_t> seq;
};
JoinSlot join_table[kJoinSlots];

void remember_handle(pthread_t h, std::uint64_t seq) {
  auto key = static_cast<std::uint64_t>(h);
  std::size_t i = (key * 0x9e3779b97f4a7c15ull) >> 50;
  for (std::size_t probe = 0; probe < kJoinSlots; ++probe, i = (i + 1) % kJoinSlots) {
    std::uint64_t cur = join_table[i].handle.load(std::memory_order_acquire);
    if (cur == key ||
        (cur == 0 && join_table[i].handle.compare_exchange_strong(cur, key)) || cur == key) {
      join_table[i].seq.store(seq, std::memory_order_release);
      return;
    }
  }
}

std::uint64_t lookup_handle(pthread_t h) {
  auto key = static_cast<std::uint64_t>(h);
  std::size_t i = (key * 0x9e3779b97f4a7c15ull) >> 50;
  for (std::size_t probe = 0; probe < kJoinSlots; ++probe, i = (i + 1) % kJoinSlots) {
    std::uint64_t cur = join_table[i].handle.load(std::memory_order_acquire);
    if (cur == key) return join_table[i].seq.load(std::memory_order_acquire);
    if (cur == 0) return 0;
  }
  return 0;
}

void* thread_main(void* p) {
  StartArgs a = *static_cast<StartArgs*>(p);
  free(p);
  start_thread(a.seq);
  return a.fn(a.arg);
}

bool kernel_trusts_tsc() {
#if defined(__x86_64__)
  int fd = open("/sys/devices/system/clocksource/clocksource0/current_clocksource",
                O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[16] = {};
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  return n >= 3 && strncmp(buf, "tsc", 3) == 0;
#else
  return false;
#endif
}

// Measures what one recorded lock/unlock pair costs on top of an unrecorded one. The analyzer
// takes half of it away from each recorded event.
void measure_hook_cost() {
  static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  constexpr int kRounds = 2000;
  ThreadState* t = self;
  if (t == nullptr) return;
  std::uint64_t best_real = ~0ull, best_hook = ~0ull;
  const std::size_t start = t->count.load(std::memory_order_relaxed);
  for (int rep = 0; rep < 5; ++rep) {
    std::uint64_t a = now();
    for (int i = 0; i < kRounds; ++i) {
      real.mutex_lock(&m);
      real.mutex_unlock(&m);
    }
    std::uint64_t b = now();
    for (int i = 0; i < kRounds; ++i) {
      real.mutex_trylock(&m);
      acquired(t, EventType::kLock, &m, nullptr);
      release(t, &m, nullptr, [] { return real.mutex_unlock(&m); });
    }
    std::uint64_t c = now();
    t->count.store(start, std::memory_order_release);
    if (b - a < best_real) best_real = b - a;
    if (c - b < best_hook) best_hook = c - b;
  }
  if (best_hook > best_real) hook_cost_ticks = (best_hook - best_real) / (2 * kRounds);
}

__attribute__((constructor)) void init() {
  resolve_all();
  const char* dir = getenv("LOCK_WHATIF_DIR");
  if (dir == nullptr || *dir == 0 || strlen(dir) >= sizeof(out_dir)) return;
  strcpy(out_dir, dir);
  if (const char* s = getenv("LOCK_WHATIF_STACKS")) want_stacks = strcmp(s, "0") != 0;
  if (const char* s = getenv("LOCK_WHATIF_MAX_MB")) {
    std::uint64_t mb = strtoull(s, nullptr, 10);
    if (mb > 0) max_bytes = mb << 20;
  }
  use_tsc = kernel_trusts_tsc();
  cal_ticks0 = now();
  cal_ns0 = lockwhatif::mono_ns();
  if (use_tsc) {
    std::uint64_t end = cal_ns0 + 2'000'000, ns;
    do {
      ns = lockwhatif::mono_ns();
    } while (ns < end);
    double per_ns = static_cast<double>(now() - cal_ticks0) / static_cast<double>(ns - cal_ns0);
    checkpoint_ticks = static_cast<std::uint64_t>(kCheckpointNs * per_ns);
    slow_release_ticks = static_cast<std::uint64_t>(kSlowReleaseNs * per_ns);
  }
  // The first backtrace() call loads libgcc and allocates; do that here, not in a hook.
  void* warm[4];
  backtrace(warm, 4);
  pthread_key_create(&exit_key, end_thread);
  pthread_atfork(nullptr, nullptr, after_fork_child);
  recording.store(true, std::memory_order_release);
  start_thread(0);
  measure_hook_cost();
  if (self != nullptr) {
    // Restart the thread's clock after calibration.
    self->count.store(0, std::memory_order_release);
    std::uint64_t ts = now();
    push(self, Event::make(EventType::kThreadStart, ts, 0, 0));
    checkpoint(self, ts);
  }
}

__attribute__((destructor)) void fini() { finish_process(); }

}  // namespace

#define RA __builtin_return_address(0)

// ---------------------------------------------------------------- mutex

EXPORT int pthread_mutex_lock(pthread_mutex_t* m) {
  ENSURE_REAL();
  ThreadState* t = active();
  if (t == nullptr) return real.mutex_lock(m);
  void* ra = RA;
  note_site(t, ra);
  int rc = real.mutex_trylock(m);
  if (rc == 0) {
    acquired(t, EventType::kLock, m, ra);
    return 0;
  }
  if (rc != EBUSY) {
    // EOWNERDEAD and friends: the lock is held, but in a state the caller must handle.
    if (rc == EOWNERDEAD) acquired(t, EventType::kLock, m, ra);
    return rc;
  }
  about_to_block(t, EventType::kLockBegin, m, ra);
  rc = real.mutex_lock(m);
  if (rc == 0 || rc == EOWNERDEAD) acquired(t, EventType::kLockEnd, m, ra);
  return rc;
}

EXPORT int pthread_mutex_trylock(pthread_mutex_t* m) {
  ENSURE_REAL();
  int rc = real.mutex_trylock(m);
  ThreadState* t = active();
  if (t != nullptr && rc == 0) {
    note_site(t, RA);
    acquired(t, EventType::kTryLock, m, RA);
  }
  return rc;
}

template <typename Call>
static int timed_lock(pthread_mutex_t* m, void* ra, Call call) {
  ThreadState* t = active();
  if (t == nullptr) return call();
  note_site(t, ra);
  int rc = real.mutex_trylock(m);
  if (rc == 0) {
    acquired(t, EventType::kLock, m, ra);
    return 0;
  }
  about_to_block(t, EventType::kLockBegin, m, ra);
  rc = call();
  if (rc == 0) acquired(t, EventType::kLockEnd, m, ra);
  return rc;
}

EXPORT int pthread_mutex_timedlock(pthread_mutex_t* m, const timespec* ts) {
  ENSURE_REAL();
  return timed_lock(m, RA, [=] { return real.mutex_timedlock(m, ts); });
}

EXPORT int pthread_mutex_clocklock(pthread_mutex_t* m, clockid_t c, const timespec* ts) {
  ENSURE_REAL();
  return timed_lock(m, RA, [=] { return real.mutex_clocklock(m, c, ts); });
}

EXPORT int pthread_mutex_unlock(pthread_mutex_t* m) {
  ENSURE_REAL();
  ThreadState* t = active();
  if (t == nullptr) return real.mutex_unlock(m);
  return release(t, m, RA, [=] { return real.mutex_unlock(m); });
}

// ---------------------------------------------------------------- rwlock

template <typename Try, typename Lock>
static int rw_lock(pthread_rwlock_t* l, void* ra, bool shared, Try try_lock, Lock lock) {
  ThreadState* t = active();
  if (t == nullptr) return lock(l);
  note_site(t, ra);
  int rc = try_lock(l);
  if (rc == 0) {
    acquired(t, shared ? EventType::kReadLock : EventType::kLock, l, ra);
    return 0;
  }
  about_to_block(t, shared ? EventType::kReadLockBegin : EventType::kLockBegin, l, ra);
  rc = lock(l);
  if (rc == 0) acquired(t, shared ? EventType::kReadLockEnd : EventType::kLockEnd, l, ra);
  return rc;
}

EXPORT int pthread_rwlock_rdlock(pthread_rwlock_t* l) {
  ENSURE_REAL();
  return rw_lock(l, RA, true, real.tryrd, real.rd);
}

EXPORT int pthread_rwlock_wrlock(pthread_rwlock_t* l) {
  ENSURE_REAL();
  return rw_lock(l, RA, false, real.trywr, real.wr);
}

EXPORT int pthread_rwlock_tryrdlock(pthread_rwlock_t* l) {
  ENSURE_REAL();
  int rc = real.tryrd(l);
  ThreadState* t = active();
  if (t != nullptr && rc == 0) acquired(t, EventType::kTryReadLock, l, RA);
  return rc;
}

EXPORT int pthread_rwlock_trywrlock(pthread_rwlock_t* l) {
  ENSURE_REAL();
  int rc = real.trywr(l);
  ThreadState* t = active();
  if (t != nullptr && rc == 0) acquired(t, EventType::kTryLock, l, RA);
  return rc;
}

EXPORT int pthread_rwlock_unlock(pthread_rwlock_t* l) {
  ENSURE_REAL();
  ThreadState* t = active();
  if (t == nullptr) return real.rwunlock(l);
  return release(t, l, RA, [=] { return real.rwunlock(l); });
}

// ---------------------------------------------------------------- condition variable

EXPORT int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
  ENSURE_REAL();
  return wait_on(c, m, RA, [=] { return real.cond_wait(c, m); });
}

EXPORT int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const timespec* ts) {
  ENSURE_REAL();
  return wait_on(c, m, RA, [=] { return real.cond_timedwait(c, m, ts); });
}

EXPORT int pthread_cond_clockwait(pthread_cond_t* c, pthread_mutex_t* m, clockid_t id,
                                  const timespec* ts) {
  ENSURE_REAL();
  return wait_on(c, m, RA, [=] { return real.cond_clockwait(c, m, id, ts); });
}

EXPORT int pthread_cond_signal(pthread_cond_t* c) {
  ENSURE_REAL();
  return wake(EventType::kCondSignal, c, RA, [=] { return real.cond_signal(c); });
}

EXPORT int pthread_cond_broadcast(pthread_cond_t* c) {
  ENSURE_REAL();
  return wake(EventType::kCondBroadcast, c, RA, [=] { return real.cond_broadcast(c); });
}

// ---------------------------------------------------------------- barrier

EXPORT int pthread_barrier_wait(pthread_barrier_t* b) {
  ENSURE_REAL();
  ThreadState* t = active();
  if (t == nullptr) return real.barrier_wait(b);
  maybe_drain(t);
  about_to_block(t, EventType::kBarrierBegin, b, RA);
  int rc = real.barrier_wait(b);
  std::uint64_t ts = now();
  push(t, Event::make(EventType::kBarrierEnd, ts, addr(b), 0));
  maybe_checkpoint(t, ts);
  return rc;
}

// ---------------------------------------------------------------- threads

EXPORT int pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*),
                          void* arg) {
  ENSURE_REAL();
  ThreadState* t = active();
  if (t == nullptr) return real.create(out, attr, fn, arg);
  auto* a = static_cast<StartArgs*>(malloc(sizeof(StartArgs)));
  if (a == nullptr) return real.create(out, attr, fn, arg);
  const std::uint64_t seq = next_thread_seq.fetch_add(1, std::memory_order_relaxed);
  *a = {fn, arg, seq};
  maybe_drain(t);
  push(t, Event::make(EventType::kCreate, now(), seq, addr(RA)));
  int rc = real.create(out, attr, thread_main, a);
  if (rc != 0) {
    free(a);
    return rc;
  }
  remember_handle(*out, seq);
  return 0;
}

EXPORT int pthread_join(pthread_t h, void** result) {
  ENSURE_REAL();
  ThreadState* t = active();
  if (t == nullptr) return real.join(h, result);
  const std::uint64_t seq = lookup_handle(h);
  maybe_drain(t);
  about_to_block(t, EventType::kJoinBegin, reinterpret_cast<void*>(seq), RA);
  int rc = real.join(h, result);
  std::uint64_t ts = now();
  push(t, Event::make(EventType::kJoinEnd, ts, seq, 0));
  maybe_checkpoint(t, ts);
  return rc;
}

// _exit skips destructors, so the buffers have to be written here.
EXPORT __attribute__((noreturn)) void _exit(int code) {
  ENSURE_REAL();
  finish_process();
  real.exit_now(code);
  __builtin_unreachable();
}
EXPORT __attribute__((noreturn)) void _Exit(int code) { _exit(code); }
