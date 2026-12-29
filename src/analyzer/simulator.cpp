#include "simulator.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <queue>
#include <random>

namespace lockwhatif {
namespace {

enum class Phase : std::uint8_t {
  kNextOp,        // go on with the op at `pc`
  kRetryLock,     // came back from a futex call: look at the lock again
  kReacquire,     // woken from a condition variable: needs the mutex back
};

struct Thread {
  std::size_t pc = 0;
  std::uint64_t cpu_left = 0;     // must be spent before `phase` continues
  Phase phase = Phase::kNextOp;
  bool done = false;
  bool blocked = true;
  std::uint64_t wait_since = 0;
  std::uint64_t slice_left = 0;
  std::uint32_t lock = 0;         // the lock it is trying to get
  std::uint32_t held = 0;         // locks held now
  std::uint64_t held_since = 0;   // for the timeline: when `held` left 0
  std::uint32_t held_first = 0;   // and by taking which lock
  std::uint64_t off_since = 0;
  std::vector<std::uint32_t> pretended;  // see kLock with a try flag
  bool shared = false;
  bool about_to_sleep = false;
};

// Follows glibc's default mutex, whose futex word is 0 (free), 1 (locked) or 2 (locked, maybe
// waiters). A thread that gets the lock without blocking writes 1, even when others sleep on
// it, because the thread woken by the last release is still on its way and will write 2 again.
// Its release then wakes nobody. Leaving this out makes heavily contended locks look up to
// twice as fast as they are.
struct Lock {
  bool maybe_waiters = false;
  std::int32_t writer = -1;
  std::uint32_t depth = 0;        // recursion of the writer
  std::uint32_t readers = 0;
  std::deque<std::uint32_t> waiting;
};

struct SignalState {
  bool fired = false;
  std::vector<std::uint32_t> waiting;
};

struct Barrier {
  std::uint32_t arrived = 0;
  std::vector<std::uint32_t> waiting;
};

struct Happening {
  std::uint64_t time;
  std::uint64_t order;            // makes ties deterministic
  std::uint32_t thread;
  bool runnable;                  // true: becomes runnable; false: finished its CPU slice
  bool operator>(const Happening& o) const {
    return time != o.time ? time > o.time : order > o.order;
  }
};

class Simulation {
 public:
  Simulation(const Program& p, const SimOptions& o)
      : prog_(p), opt_(o), rng_(o.seed), threads_(p.threads.size()), locks_(p.locks.size()),
        signals_(p.signals + 1), barriers_(p.barrier_sizes.size()), joiners_(p.threads.size()),
        slice_len_(p.threads.size(), 0),
        shared_lock_(p.locks.size(), false), idle_(o.cores > 0 ? o.cores : p.cpus) {
    result_.lock_wait_ns.assign(p.locks.size(), 0);
    for (const auto& ops : p.threads)
      for (const Op& op : ops)
        if (op.kind == OpKind::kReadLock) shared_lock_[op.id] = true;
  }

  SimResult run() {
    for (std::uint32_t t = 0; t < threads_.size(); ++t)
      if (!prog_.started_by_create[t]) post(prog_.start_ns[t], t, true);
    while (!events_.empty()) {
      Happening h = events_.top();
      events_.pop();
      now_ = h.time;
      if (h.runnable) {
        make_ready(h.thread);
      } else {
        Thread& t = threads_[h.thread];
        t.cpu_left -= slice_len_[h.thread];
        t.slice_left -= std::min(t.slice_left, slice_len_[h.thread]);
        if (t.slice_left == 0 && !ready_.empty()) {
          ready_.push_back(h.thread);
          ++idle_;
        } else {
          if (t.slice_left == 0) t.slice_left = opt_.slice_ns;
          advance(h.thread);
        }
      }
      dispatch();
    }
    finish();
    return std::move(result_);
  }

 private:
  void post(std::uint64_t time, std::uint32_t t, bool runnable) {
    events_.push({time, order_++, t, runnable});
  }
  void make_ready(std::uint32_t t) {
    Thread& th = threads_[t];
    if (th.phase == Phase::kNextOp || th.phase == Phase::kReacquire)
      span(t, Span::kOffCpu, 0, th.off_since);
    th.blocked = false;
    ready_.push_back(t);
  }
  void dispatch() {
    while (idle_ > 0 && !ready_.empty()) {
      const std::uint32_t t = ready_.front();
      ready_.pop_front();
      --idle_;
      threads_[t].slice_left = opt_.slice_ns;
      advance(t);
    }
  }
  std::uint64_t latency() {
    const auto& v = prog_.costs.latency_ns;
    if (v.empty()) return 30'000;
    // rng() % n instead of a std distribution: identical results on every standard library.
    return v[rng_() % v.size()];
  }
  void block(std::uint32_t t) {
    threads_[t].blocked = true;
    threads_[t].off_since = now_;
    ++idle_;
  }
  void span(std::uint32_t t, Span::Kind k, std::uint32_t lock, std::uint64_t from) {
    if (opt_.timeline && now_ > from) result_.spans.push_back({t, k, lock, from, now_});
  }

  bool can_acquire(std::uint32_t ti, std::uint32_t id, bool shared) const {
    const Lock& l = locks_[id];
    if (l.writer >= 0) return !shared && l.writer == static_cast<std::int32_t>(ti);
    return shared || l.readers == 0;
  }

  // `slow` means the thread came through the blocking path.
  bool try_acquire(std::uint32_t ti, std::uint32_t id, bool shared, bool slow) {
    Lock& l = locks_[id];
    if (l.writer >= 0 || l.readers > 0) {
      if (l.writer != static_cast<std::int32_t>(ti)) l.maybe_waiters = true;
    } else {
      l.maybe_waiters = slow;
    }
    if (shared) {
      if (l.writer >= 0) return false;
      ++l.readers;
      return true;
    }
    if (l.writer == static_cast<std::int32_t>(ti)) {
      ++l.depth;
      return true;
    }
    if (l.writer >= 0 || l.readers > 0) return false;
    l.writer = static_cast<std::int32_t>(ti);
    l.depth = 1;
    return true;
  }

  // Returns the CPU time the releasing thread spends on waking others. The lock is not handed
  // over: like glibc's default mutex, whoever runs first gets it.
  std::uint64_t release(std::uint32_t id) {
    Lock& l = locks_[id];
    if (l.writer >= 0) {
      if (--l.depth > 0) return 0;
      l.writer = -1;
    } else if (l.readers > 0 && --l.readers > 0) {
      return 0;
    }
    if (!l.maybe_waiters && !shared_lock_[id]) return 0;
    if (l.waiting.empty()) return l.maybe_waiters ? prog_.costs.empty_wake_ns : 0;
    const bool readers = threads_[l.waiting.front()].shared;
    std::uint64_t cost = 0;
    for (auto it = l.waiting.begin(); it != l.waiting.end();) {
      if (threads_[*it].shared != readers) {
        ++it;
        continue;
      }
      post(now_ + latency(), *it, true);
      cost += prog_.costs.wake_call_ns;
      it = l.waiting.erase(it);
      if (!readers) break;
    }
    return cost;
  }

  void drop_held(std::uint32_t ti) {
    Thread& t = threads_[ti];
    if (t.held > 0 && --t.held == 0) span(ti, Span::kHold, t.held_first, t.held_since);
  }

  void got_lock(std::uint32_t ti) {
    Thread& t = threads_[ti];
    result_.lock_wait_ns[t.lock] += now_ - t.wait_since;
    span(ti, Span::kWaitLock, t.lock, t.wait_since);
    t.phase = Phase::kNextOp;
    if (t.held++ == 0) {
      t.held_since = now_;
      t.held_first = t.lock;
    }
    t.about_to_sleep = false;
    ++t.pc;
  }

  // Runs thread `ti`, which has a core, until it needs CPU time or blocks.
  void advance(std::uint32_t ti) {
    Thread& t = threads_[ti];
    const auto& ops = prog_.threads[ti];
    for (;;) {
      if (t.cpu_left > 0) {
        slice_len_[ti] = std::min(t.cpu_left, t.slice_left);
        post(now_ + slice_len_[ti], ti, false);
        return;
      }
      if (t.phase == Phase::kRetryLock) {
        // Mirrors __lll_lock_wait: swap in a 2; if the lock was busy, ask the kernel to sleep
        // for as long as the word still is 2. By the time the kernel looks, the lock may have
        // been released, or released and taken by a thread that wrote 1. Then the call returns
        // at once and the loop starts over.
        if (t.about_to_sleep) {
          const Lock& l = locks_[t.lock];
          const bool still_two = (l.writer >= 0 || l.readers > 0) && l.maybe_waiters;
          if (!still_two) {
            t.about_to_sleep = false;
            t.cpu_left = prog_.costs.retry_ns / 2;
            continue;
          }
        } else {
          if (try_acquire(ti, t.lock, t.shared, true)) {
            got_lock(ti);
          } else {
            t.about_to_sleep = true;
            t.cpu_left = prog_.costs.retry_ns / 2;
          }
          continue;
        }
        t.about_to_sleep = false;
        locks_[t.lock].waiting.push_back(ti);
        block(ti);
        return;
      }
      if (t.phase == Phase::kReacquire) {
        t.wait_since = now_;
        t.shared = false;
        if (try_acquire(ti, t.lock, false, true)) {
          got_lock(ti);
        } else {
          t.phase = Phase::kRetryLock;
          t.about_to_sleep = true;
          t.cpu_left = prog_.costs.retry_ns / 2;
        }
        continue;
      }
      if (t.pc == ops.size()) {
        end_thread(ti);
        return;
      }
      const Op& op = ops[t.pc];
      switch (op.kind) {
        case OpKind::kCompute:
          t.cpu_left = op.ns;
          ++t.pc;
          break;
        case OpKind::kDelay:
          ++t.pc;
          block(ti);
          post(now_ + op.ns, ti, true);
          return;
        case OpKind::kLock:
        case OpKind::kReadLock:
          t.lock = op.id;
          t.shared = op.kind == OpKind::kReadLock;
          t.wait_since = now_;
          if (op.arg == kAcquiredByTry && t.held > 0 && !can_acquire(ti, op.id, t.shared)) {
            // std::lock and similar code back off when a second lock is busy and start again in
            // another order, so the recorded order is not one that could be waited for without
            // risking a deadlock. Go on as if the lock had been free.
            t.pretended.push_back(op.id);
            ++t.pc;
            break;
          }
          if (try_acquire(ti, op.id, t.shared, false)) {
            got_lock(ti);
          } else {
            t.phase = Phase::kRetryLock;
            t.about_to_sleep = true;
            t.cpu_left = prog_.costs.retry_ns / 2;
          }
          break;
        case OpKind::kUnlock:
          ++t.pc;
          if (auto it = std::find(t.pretended.begin(), t.pretended.end(), op.id);
              it != t.pretended.end()) {
            t.pretended.erase(it);
            break;
          }
          drop_held(ti);
          t.cpu_left = release(op.id);
          break;
        case OpKind::kWait: {
          // If the signal has already happened, the condition this thread waited for already
          // holds, so the real program would not have waited either.
          if (op.arg != 0 && signals_[op.arg - 1].fired) {
            ++t.pc;
            break;
          }
          release(op.id);
          drop_held(ti);
          t.lock = op.id;
          t.phase = Phase::kReacquire;
          block(ti);
          if (op.arg != 0) {
            signals_[op.arg - 1].waiting.push_back(ti);
          } else {
            post(now_ + op.ns, ti, true);
          }
          return;
        }
        case OpKind::kSignal: {
          SignalState& s = signals_[op.id];
          s.fired = true;
          for (std::uint32_t w : s.waiting) post(now_ + latency(), w, true);
          t.cpu_left = s.waiting.size() * prog_.costs.wake_call_ns;
          s.waiting.clear();
          ++t.pc;
          break;
        }
        case OpKind::kCreate:
          first_create_ = std::min(first_create_, now_);
          post(now_ + op.ns, op.id, true);
          ++t.pc;
          break;
        case OpKind::kJoin:
          ++t.pc;
          if (!threads_[op.id].done) {
            joiners_[op.id].push_back(ti);
            block(ti);
            return;
          }
          break;
        case OpKind::kBarrier: {
          Barrier& b = barriers_[op.id];
          ++t.pc;
          if (++b.arrived < prog_.barrier_sizes[op.id]) {
            b.waiting.push_back(ti);
            block(ti);
            return;
          }
          for (std::uint32_t w : b.waiting) post(now_ + latency(), w, true);
          t.cpu_left = b.waiting.size() * prog_.costs.wake_call_ns;
          b.waiting.clear();
          break;
        }
      }
    }
  }

  void end_thread(std::uint32_t ti) {
    threads_[ti].done = true;
    block(ti);
    result_.total_ns = std::max(result_.total_ns, now_);
    if (prog_.started_by_create[ti]) last_worker_ = std::max(last_worker_, now_);
    for (std::uint32_t j : joiners_[ti]) post(now_ + latency(), j, true);
  }

  void finish() {
    if (opt_.timeline) {
      now_ = result_.total_ns;
      for (std::uint32_t i = 0; i < threads_.size(); ++i)
        if (threads_[i].done) span(i, Span::kOffCpu, 0, threads_[i].off_since);
    }
    std::size_t stuck = 0;
    std::string where;
    for (std::uint32_t i = 0; i < threads_.size(); ++i) {
      if (threads_[i].done) continue;
      if (stuck++ == 0) where = "thread " + std::to_string(i);
    }
    result_.finished = stuck == 0;
    if (stuck > 0)
      result_.stuck = std::to_string(stuck) + " thread(s) never finished, first: " + where +
                      ". Changing the order of lock acquisitions made the replay deadlock.";
    if (last_worker_ > first_create_) result_.workers_ns = last_worker_ - first_create_;
  }

  const Program& prog_;
  const SimOptions& opt_;
  std::mt19937_64 rng_;
  std::vector<Thread> threads_;
  std::vector<Lock> locks_;
  std::vector<SignalState> signals_;
  std::vector<Barrier> barriers_;
  std::vector<std::vector<std::uint32_t>> joiners_;
  std::vector<std::uint64_t> slice_len_;
  std::vector<bool> shared_lock_;   // reader-writer locks: a release always wakes sleepers
  std::deque<std::uint32_t> ready_;
  std::priority_queue<Happening, std::vector<Happening>, std::greater<>> events_;
  std::uint64_t now_ = 0;
  std::uint64_t order_ = 0;
  int idle_;
  std::uint64_t first_create_ = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t last_worker_ = 0;
  SimResult result_;
};

}  // namespace

SimResult simulate(const Program& program, const SimOptions& options) {
  return Simulation(program, options).run();
}

}  // namespace lockwhatif
