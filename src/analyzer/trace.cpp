#include "trace.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace lockwhatif {
namespace fs = std::filesystem;

namespace {

std::uint64_t meta_u64(const Trace& t, const std::string& key) {
  auto it = t.meta.find(key);
  if (it == t.meta.end()) throw std::runtime_error("trace metadata has no '" + key + "'");
  std::uint64_t v = 0;
  const std::string& s = it->second;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size())
    throw std::runtime_error("trace metadata '" + key + "' is not a number");
  return v;
}

// "<pid>.<tid>.<suffix>" or "<pid>.<suffix>"
bool parse_name(const fs::path& p, int& pid, int& tid, std::string& suffix) {
  std::istringstream in(p.filename().string());
  std::string a, b, c;
  if (!std::getline(in, a, '.') || !std::getline(in, b, '.')) return false;
  std::getline(in, c);
  auto num = [](const std::string& s, int& out) {
    auto [e, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && e == s.data() + s.size();
  };
  if (!num(a, pid)) return false;
  if (c.empty()) {
    tid = 0;
    suffix = b;
    return true;
  }
  suffix = c;
  return num(b, tid);
}

}  // namespace

Trace read_trace(const fs::path& dir, int pid) {
  if (!fs::is_directory(dir)) throw std::runtime_error("no trace directory at " + dir.string());
  std::map<int, std::uint64_t> bytes;
  std::map<int, bool> complete;
  for (const auto& e : fs::directory_iterator(dir)) {
    int p = 0, t = 0;
    std::string suffix;
    if (!parse_name(e.path(), p, t, suffix)) continue;
    if (suffix == "events") bytes[p] += e.file_size();
    if (suffix == "meta") complete[p] = true;
  }
  if (bytes.empty())
    throw std::runtime_error(
        "the trace has no events. Statically linked programs cannot be recorded.");
  if (pid == 0) {
    for (const auto& [p, n] : bytes)
      if (complete.count(p) && (pid == 0 || n > bytes[pid])) pid = p;
    if (pid == 0)
      throw std::runtime_error(
          "the recorded program did not exit normally (killed by a signal?), so the trace has "
          "no closing metadata");
  } else if (!complete.count(pid)) {
    throw std::runtime_error("no complete trace for process " + std::to_string(pid));
  }

  Trace out;
  out.pid = pid;
  out.dir = dir;
  out.other_processes = bytes.size() - 1;
  const std::string prefix = std::to_string(pid) + ".";
  std::ifstream meta(dir / (prefix + "meta"));
  for (std::string line; std::getline(meta, line);) {
    if (auto eq = line.find('='); eq != std::string::npos)
      out.meta[line.substr(0, eq)] = line.substr(eq + 1);
  }
  if (meta_u64(out, "version") != static_cast<std::uint64_t>(kFormatVersion))
    throw std::runtime_error("the trace was written by a different version; record it again");
  const std::uint64_t t0 = meta_u64(out, "ticks0"), t1 = meta_u64(out, "ticks1");
  const std::uint64_t n0 = meta_u64(out, "ns0"), n1 = meta_u64(out, "ns1");
  if (t1 <= t0 || n1 <= n0) throw std::runtime_error("the trace clock did not advance");
  const double ns_per_tick = static_cast<double>(n1 - n0) / static_cast<double>(t1 - t0);
  out.hook_cost_ns = static_cast<std::uint64_t>(
      static_cast<double>(meta_u64(out, "hook_cost_ticks")) * ns_per_tick);

  for (const auto& e : fs::directory_iterator(dir)) {
    int p = 0, tid = 0;
    std::string suffix;
    if (!parse_name(e.path(), p, tid, suffix) || p != pid) continue;
    if (suffix == "events") {
      if (e.file_size() % sizeof(Event) != 0)
        throw std::runtime_error("truncated trace file " + e.path().string());
      ThreadTrace t;
      t.tid = tid;
      t.events.resize(e.file_size() / sizeof(Event));
      std::ifstream in(e.path(), std::ios::binary);
      in.read(reinterpret_cast<char*>(t.events.data()),
              static_cast<std::streamsize>(e.file_size()));
      if (!in) throw std::runtime_error("cannot read " + e.path().string());
      if (t.events.empty()) continue;
      std::uint64_t last = 0;
      for (Event& ev : t.events) {
        const auto ty = static_cast<int>(ev.type());
        if (ty < 1 || ty > static_cast<int>(EventType::kTryReadLock))
          throw std::runtime_error("corrupt event in " + e.path().string());
        ev.ts = ev.ts <= t0 ? 0
                            : static_cast<std::uint64_t>(static_cast<double>(ev.ts - t0) *
                                                         ns_per_tick);
        // The TSC is synchronized across cores, but not to the last tick.
        ev.ts = std::max(ev.ts, last);
        last = ev.ts;
      }
      out.threads.push_back(std::move(t));
    } else if (suffix == "stacks") {
      std::ifstream in(e.path());
      for (std::string line; std::getline(in, line);) {
        std::istringstream ls(line);
        std::uint64_t key = 0, f = 0;
        ls >> std::hex >> key;
        std::vector<std::uint64_t> frames;
        while (ls >> f) frames.push_back(f);
        out.stacks.emplace(key, std::move(frames));
      }
    }
  }
  std::sort(out.threads.begin(), out.threads.end(), [](const ThreadTrace& a, const ThreadTrace& b) {
    return a.events.front().ts < b.events.front().ts;
  });
  return out;
}

namespace {

// An op being built. Compute segments keep their wall time until the window between two
// checkpoints is complete, because only then is it known how much of it was spent on a CPU.
struct Builder {
  std::vector<Op> ops;
  std::vector<std::size_t> window;  // indices of kCompute ops in the open window
  std::uint64_t window_compute = 0;
  std::uint64_t window_wait = 0;    // wall time in recorded waits, minus their CPU part
  std::uint64_t window_excluded_cpu = 0;
  std::uint64_t hook_ns = 0;
  bool have_checkpoint = false;
  std::uint64_t cp_ts = 0, cp_cpu = 0, cp_delay = 0;

  void compute(std::uint64_t wall) {
    if (wall == 0) return;
    window_compute += wall;
    window.push_back(ops.size());
    ops.push_back({OpKind::kCompute, 0, 0, wall});
  }
};

constexpr std::uint64_t kBlockingCpuNs = 3000;  // CPU used by one trip into futex and back
constexpr std::uint64_t kOffCpuNoiseNs = 20'000;

// Splits the window's off-CPU time: pre-emption is dropped, because the simulator models the
// scheduler itself; the rest is a sleep or I/O and becomes a delay after the longest segments.
void close_window(Builder& b, std::uint64_t ts, std::uint64_t cpu, std::uint64_t delay,
                  std::uint64_t& unexplained) {
  if (b.have_checkpoint && ts > b.cp_ts) {
    const std::uint64_t wall = ts - b.cp_ts;
    const std::uint64_t on_cpu = cpu - b.cp_cpu;
    const std::uint64_t off = wall > on_cpu ? wall - on_cpu : 0;
    std::uint64_t off_compute = off > b.window_wait ? off - b.window_wait : 0;
    off_compute = std::min(off_compute, b.window_compute);
    if (off_compute > kOffCpuNoiseNs) {
      std::uint64_t preempted = std::min(off_compute, delay - b.cp_delay);
      std::vector<std::size_t> longest = b.window;
      std::sort(longest.begin(), longest.end(),
                [&](std::size_t x, std::size_t y) { return b.ops[x].ns > b.ops[y].ns; });
      for (std::size_t i : longest) {
        if (off_compute == 0) break;
        std::uint64_t cut = std::min(off_compute, b.ops[i].ns);
        off_compute -= cut;
        b.ops[i].ns -= cut;
        std::uint64_t from_preemption = std::min(preempted, cut);
        preempted -= from_preemption;
        cut -= from_preemption;
        if (cut > 0) {
          // Keep the op count stable: the delay is stored in `arg`/`id` and split out later.
          b.ops[i].id = static_cast<std::uint32_t>(cut >> 32);
          b.ops[i].arg = static_cast<std::uint32_t>(cut);
          unexplained += cut;
        }
      }
    }
  }
  b.window.clear();
  b.window_compute = b.window_wait = 0;
  b.have_checkpoint = true;
  b.cp_ts = ts;
  b.cp_cpu = cpu;
  b.cp_delay = delay;
}

struct CondWait {
  std::size_t thread, op;
  std::uint64_t begin, end;
  bool timed_out;
};
struct CondSignal {
  std::uint64_t ts;
  std::uint32_t id;
  bool broadcast;
  bool used = false;
};
struct LockPoint {
  std::uint64_t ts;
  std::uint64_t wait;  // for a contended acquisition
  bool acquire;
};
struct BarrierPoint {
  std::uint64_t ts;
  std::size_t thread, op;
  bool begin;
};

std::uint64_t median(std::vector<std::uint64_t> v) {
  auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
  std::nth_element(v.begin(), mid, v.end());
  return *mid;
}

}  // namespace

void WakeCosts::refine(const std::vector<std::uint64_t>& releases,
                       const std::vector<std::uint64_t>& waits,
                       std::vector<std::uint64_t> latencies) {
  constexpr std::size_t kEnough = 50;
  // Slow releases come in two kinds: a system call that found nobody asleep, and a wake-up.
  std::vector<std::uint64_t> empty, real;
  for (std::uint64_t v : releases) (v < wake_call_ns / 2 ? empty : real).push_back(v);
  if (empty.size() >= kEnough) empty_wake_ns = median(empty);
  if (real.size() >= kEnough) wake_call_ns = median(real);

  // Nothing wakes faster than the calibration's fastest wake-ups. Shorter waits never slept,
  // and shorter "latencies" belong to waiters that were already awake.
  const std::uint64_t floor = latency_ns.empty() ? 5000 : latency_ns[latency_ns.size() / 100];
  std::vector<std::uint64_t> awake;
  for (std::uint64_t v : waits)
    if (v < floor) awake.push_back(v);
  // These waits include the rest of the holder's critical section, so take a low quantile.
  if (awake.size() >= kEnough) {
    auto q = awake.begin() + static_cast<std::ptrdiff_t>(awake.size() / 4);
    std::nth_element(awake.begin(), q, awake.end());
    retry_ns = std::max(retry_ns, *q);
  }
  std::erase_if(latencies, [&](std::uint64_t v) { return v < floor; });
  if (latencies.size() >= kEnough) {
    std::sort(latencies.begin(), latencies.end());
    latency_ns = std::move(latencies);
  }
}

Program build_program(const Trace& trace, const WakeCosts& calibrated) {
  Program prog;
  prog.exe = trace.meta.count("exe") ? trace.meta.at("exe") : "";
  prog.cpus = static_cast<int>(std::max<std::uint64_t>(1, meta_u64(trace, "cpus")));

  std::unordered_map<std::uint64_t, std::uint32_t> lock_ids;
  std::vector<std::unordered_map<std::uint64_t, std::uint64_t>> lock_sites;
  auto lock_id = [&](std::uint64_t address) {
    auto [it, fresh] = lock_ids.emplace(address, static_cast<std::uint32_t>(prog.locks.size()));
    if (fresh) {
      prog.locks.push_back({});
      prog.locks.back().address = address;
      lock_sites.emplace_back();
    }
    return it->second;
  };

  std::unordered_map<std::uint64_t, std::uint32_t> thread_by_seq;
  for (std::size_t i = 0; i < trace.threads.size(); ++i) {
    const Event& e = trace.threads[i].events.front();
    if (e.type() == EventType::kThreadStart && e.obj != 0)
      thread_by_seq.emplace(e.obj, static_cast<std::uint32_t>(i));
  }

  const std::size_t n = trace.threads.size();
  std::vector<Builder> builders(n);
  prog.started_by_create.assign(n, false);
  prog.start_ns.assign(n, 0);
  std::map<std::uint64_t, std::vector<CondWait>> waits;
  std::map<std::uint64_t, std::vector<CondSignal>> signals;
  std::vector<std::vector<LockPoint>> lock_points;
  std::map<std::uint64_t, std::vector<BarrierPoint>> barriers;
  std::vector<std::uint64_t> release_costs;
  std::uint64_t first = std::numeric_limits<std::uint64_t>::max(), last = 0;
  std::uint64_t first_create = std::numeric_limits<std::uint64_t>::max(), last_worker = 0;

  auto points_of = [&](std::uint32_t id) -> std::vector<LockPoint>& {
    if (lock_points.size() <= id) lock_points.resize(id + 1);
    return lock_points[id];
  };

  for (std::size_t ti = 0; ti < n; ++ti) {
    const auto& events = trace.threads[ti].events;
    Builder& b = builders[ti];
    std::unordered_map<std::uint32_t, std::vector<std::uint64_t>> held;  // acquisition times
    std::uint64_t prev = events.front().ts;
    first = std::min(first, prev);
    last = std::max(last, events.back().ts);
    if (ti > 0 && events.front().obj != 0) last_worker = std::max(last_worker, events.back().ts);
    prog.start_ns[ti] = prev;
    std::uint64_t cond_mutex = 0, cond_begin = 0, cond_addr = 0;

    auto segment = [&](const Event& e) {
      std::uint64_t wall = e.ts - prev;
      const std::uint64_t cost = std::min(wall, trace.hook_cost_ns);
      b.compute(wall - cost);
      prog.hook_ns += cost;
      prev = e.ts;
    };
    auto waited = [&](std::uint64_t wall) {
      b.window_wait += wall > kBlockingCpuNs ? wall - kBlockingCpuNs : 0;
      prev += wall;
    };
    auto acquire = [&](const Event& e, OpKind kind, std::uint64_t wait, bool contended) {
      const std::uint32_t id = lock_id(e.obj);
      LockInfo& l = prog.locks[id];
      ++l.acquisitions;
      if (contended) {
        ++l.contended;
        l.wait_ns += wait;
      }
      ++lock_sites[id][e.site()];
      held[id].push_back(e.ts);
      points_of(id).push_back({e.ts, wait, true});
      b.ops.push_back({kind, id, 0, 0});
    };
    auto release = [&](std::uint64_t address, std::uint64_t ts) -> bool {
      const std::uint32_t id = lock_id(address);
      auto& h = held[id];
      if (h.empty()) return false;  // taken before recording began
      prog.locks[id].hold_ns += ts - h.back();
      h.pop_back();
      points_of(id).push_back({ts, 0, false});
      return true;
    };

    for (std::size_t i = 0; i < events.size(); ++i) {
      const Event& e = events[i];
      ++prog.events;
      switch (e.type()) {
        case EventType::kThreadStart:
        case EventType::kThreadEnd:
          segment(e);
          break;
        case EventType::kCheckpoint:
          segment(e);
          close_window(b, e.ts, e.obj, e.site(), prog.unexplained_ns);
          break;
        case EventType::kLock:
          segment(e);
          acquire(e, OpKind::kLock, 0, false);
          break;
        case EventType::kReadLock:
          segment(e);
          acquire(e, OpKind::kReadLock, 0, false);
          break;
        case EventType::kTryLock:
        case EventType::kTryReadLock:
          segment(e);
          acquire(e, e.type() == EventType::kTryLock ? OpKind::kLock : OpKind::kReadLock, 0, false);
          b.ops.back().arg = kAcquiredByTry;
          break;
        case EventType::kLockBegin:
        case EventType::kReadLockBegin: {
          segment(e);
          // A checkpoint cannot fall between the two, so the end directly follows. If it does
          // not, a timed acquisition gave up; the time then counts as an unexplained delay.
          const EventType want = e.type() == EventType::kLockBegin ? EventType::kLockEnd
                                                                   : EventType::kReadLockEnd;
          if (i + 1 < events.size() && events[i + 1].type() == want) {
            const Event& end = events[++i];
            ++prog.events;
            waited(end.ts - e.ts);
            acquire(end, want == EventType::kLockEnd ? OpKind::kLock : OpKind::kReadLock,
                    end.ts - e.ts, true);
          }
          break;
        }
        case EventType::kLockEnd:
        case EventType::kReadLockEnd:
          segment(e);
          acquire(e, e.type() == EventType::kLockEnd ? OpKind::kLock : OpKind::kReadLock, 0,
                  true);
          break;
        case EventType::kUnlock:
          segment(e);
          if (release(e.obj, e.ts)) b.ops.push_back({OpKind::kUnlock, lock_id(e.obj), 0, 0});
          break;
        case EventType::kUnlockEnd:
        case EventType::kSignalEnd:
          // Waking a waiter; the simulator charges for this only when someone waits. A release
          // too quick for a system call was merely a cache miss, which stays with the work.
          if (e.ts - prev >= calibrated.empty_wake_ns) {
            release_costs.push_back(e.ts - prev);
            prev = e.ts;
          } else {
            segment(e);
          }
          break;
        case EventType::kCondWaitBegin:
          segment(e);
          cond_mutex = e.obj;
          cond_begin = e.ts;
          release(e.obj, e.ts);
          prog.locks[lock_id(e.obj)].has_condvar = true;
          break;
        case EventType::kCondWaitCond:
          cond_addr = e.obj;
          break;
        case EventType::kCondWaitEnd: {
          waited(e.ts - prev);
          const std::uint32_t id = lock_id(e.obj);
          held[id].push_back(e.ts);
          points_of(id).push_back({e.ts, 0, true});
          if (cond_mutex == e.obj) {
            waits[cond_addr].push_back({ti, b.ops.size(), cond_begin, e.ts, e.site() == 1});
            b.ops.push_back({OpKind::kWait, id, 0, e.ts - cond_begin});
          }
          break;
        }
        case EventType::kCondSignal:
        case EventType::kCondBroadcast:
          segment(e);
          signals[e.obj].push_back(
              {e.ts, prog.signals, e.type() == EventType::kCondBroadcast});
          b.ops.push_back({OpKind::kSignal, prog.signals++, 0, 0});
          break;
        case EventType::kBarrierBegin:
          segment(e);
          barriers[e.obj].push_back({e.ts, ti, b.ops.size(), true});
          b.ops.push_back({OpKind::kBarrier, 0, 0, 0});
          break;
        case EventType::kBarrierEnd:
          waited(e.ts - prev);
          barriers[e.obj].push_back({e.ts, ti, 0, false});
          break;
        case EventType::kCreate: {
          segment(e);
          first_create = std::min(first_create, e.ts);
          auto it = thread_by_seq.find(e.obj);
          if (it != thread_by_seq.end()) {
            const std::uint64_t start = trace.threads[it->second].events.front().ts;
            // Preparing the shim's buffer is part of the recorded latency; cap it.
            const std::uint64_t latency =
                std::min<std::uint64_t>(start > e.ts ? start - e.ts : 0, 100'000);
            prog.started_by_create[it->second] = true;
            b.ops.push_back({OpKind::kCreate, it->second, 0, latency});
          }
          break;
        }
        case EventType::kJoinBegin:
          segment(e);
          break;
        case EventType::kJoinEnd: {
          auto it = thread_by_seq.find(e.obj);
          if (it != thread_by_seq.end()) {
            waited(e.ts - prev);
            b.ops.push_back({OpKind::kJoin, it->second, 0, 0});
          } else {
            segment(e);
          }
          break;
        }
        case EventType::kFlushBegin:
          segment(e);
          break;
        case EventType::kFlushEnd:
          waited(e.ts - prev);
          break;
        case EventType::kDropped:
          prog.dropped += e.obj;
          --prog.events;
          break;
      }
    }
  }

  // Which signal ended which wait. Waits are taken in the order they returned, and each takes
  // the earliest signal in its interval that has not already woken somebody.
  for (auto& [cond, ws] : waits) {
    auto& sigs = signals[cond];
    std::sort(sigs.begin(), sigs.end(),
              [](const CondSignal& a, const CondSignal& b) { return a.ts < b.ts; });
    std::sort(ws.begin(), ws.end(),
              [](const CondWait& a, const CondWait& b) { return a.end < b.end; });
    for (const CondWait& w : ws) {
      Op& op = builders[w.thread].ops[w.op];
      bool matched = false;
      if (!w.timed_out) {
        auto it = std::lower_bound(sigs.begin(), sigs.end(), w.begin,
                                   [](const CondSignal& s, std::uint64_t t) { return s.ts < t; });
        for (; it != sigs.end() && it->ts <= w.end; ++it) {
          if (it->used && !it->broadcast) continue;
          it->used = true;
          op.arg = it->id + 1;
          matched = true;
          break;
        }
        if (!matched) ++prog.unmatched_waits;
      }
      // arg = 0 keeps the recorded duration: a timeout, or a waker the trace did not see.
      if (matched) op.ns = 0;
    }
  }

  for (auto& [address, points] : barriers) {
    std::sort(points.begin(), points.end(), [](const BarrierPoint& a, const BarrierPoint& b) {
      return a.ts < b.ts || (a.ts == b.ts && a.begin && !b.begin);
    });
    std::vector<BarrierPoint> open;
    auto close = [&] {
      const auto id = static_cast<std::uint32_t>(prog.barrier_sizes.size());
      for (const BarrierPoint& p : open) builders[p.thread].ops[p.op].id = id;
      prog.barrier_sizes.push_back(static_cast<std::uint32_t>(open.size()));
      open.clear();
    };
    for (const BarrierPoint& p : points) {
      if (p.begin) {
        open.push_back(p);
      } else if (std::any_of(open.begin(), open.end(),
                             [&](const BarrierPoint& o) { return o.thread == p.thread; })) {
        close();
      }
    }
    if (!open.empty()) close();
  }

  // Wake-up latency: release of a lock to the return of the waiter that got it next. Only count
  // a release by a thread that was itself woken for the lock. Otherwise an earlier wake-up may
  // still be under way (its lock was snatched by a running thread), and the waiter that then
  // arrives looks as if it had woken in no time.
  std::vector<std::uint64_t> latencies, all_waits;
  lock_points.resize(prog.locks.size());
  for (auto& points : lock_points) {
    std::sort(points.begin(), points.end(), [](const LockPoint& a, const LockPoint& b) {
      return a.ts < b.ts || (a.ts == b.ts && !a.acquire && b.acquire);
    });
    for (std::size_t i = 2; i < points.size(); ++i) {
      if (points[i].acquire && !points[i - 1].acquire && points[i].wait > 10'000 &&
          points[i - 2].acquire && points[i - 2].wait > 10'000)
        latencies.push_back(points[i].ts - points[i - 1].ts);
    }
    for (const LockPoint& p : points)
      if (p.wait > 0) all_waits.push_back(p.wait);
  }
  prog.costs = calibrated;
  prog.costs.refine(release_costs, all_waits, std::move(latencies));

  // Split out the delays and count CPU work.
  for (Builder& b : builders) {
    std::vector<Op> ops;
    ops.reserve(b.ops.size());
    for (Op op : b.ops) {
      if (op.kind != OpKind::kCompute) {
        ops.push_back(op);
        continue;
      }
      const std::uint64_t delay = (static_cast<std::uint64_t>(op.id) << 32) | op.arg;
      if (op.ns > 0) ops.push_back({OpKind::kCompute, 0, 0, op.ns});
      if (delay > 0) ops.push_back({OpKind::kDelay, 0, 0, delay});
      prog.compute_ns += op.ns;
    }
    prog.threads.push_back(std::move(ops));
  }
  for (std::size_t i = 0; i < prog.locks.size(); ++i) {
    std::uint64_t best = 0;
    for (auto [site, count] : lock_sites[i]) {
      if (count > best || (count == best && site < prog.locks[i].top_site)) {
        best = count;
        prog.locks[i].top_site = site;
      }
    }
  }
  for (auto& s : prog.start_ns) s = s >= first ? s - first : 0;
  prog.recorded_ns = last - first;
  if (first_create < last_worker) prog.recorded_workers_ns = last_worker - first_create;
  return prog;
}

}  // namespace lockwhatif
