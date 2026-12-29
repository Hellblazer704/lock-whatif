#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "../src/analyzer/html.h"
#include "../src/analyzer/trace.h"
#include "../src/analyzer/whatif.h"
#include "check.h"

using namespace lockwhatif;
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kUs = 1000;

Op work(std::uint64_t us) { return {OpKind::kCompute, 0, 0, us * kUs}; }
Op lock(std::uint32_t id) { return {OpKind::kLock, id, 0, 0}; }
Op unlock(std::uint32_t id) { return {OpKind::kUnlock, id, 0, 0}; }

// Threads that all start at 0, with free wake-ups so results can be worked out by hand.
Program program(std::vector<std::vector<Op>> threads, std::uint32_t locks, int cpus = 8) {
  Program p;
  p.threads = std::move(threads);
  p.started_by_create.assign(p.threads.size(), false);
  p.start_ns.assign(p.threads.size(), 0);
  for (std::uint32_t i = 0; i < locks; ++i) {
    LockInfo l;
    l.name = "lock" + std::to_string(i);
    l.group = i;
    p.locks.push_back(l);
    p.groups.push_back(l.name);
  }
  p.cpus = cpus;
  p.costs.retry_ns = p.costs.empty_wake_ns = p.costs.wake_call_ns = 0;
  p.costs.latency_ns = {0};
  return p;
}

double total_us(const Program& p, int cores = 0) {
  SimOptions o;
  o.cores = cores;
  const SimResult r = simulate(p, o);
  if (!r.finished) throw std::runtime_error(r.stuck);
  return static_cast<double>(r.total_ns) / 1000.0;
}

class TempDir {
 public:
  TempDir() {
    static int n = 0;
    path = fs::temp_directory_path() /
           ("lwi-test." + std::to_string(getpid()) + "." + std::to_string(n++));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  fs::path path;
};

// One tick is one ns.
void write_trace(const fs::path& dir, const std::vector<std::vector<Event>>& threads,
                 const std::string& meta_extra = "") {
  std::ofstream(dir / "7.meta") << "version=" << kFormatVersion
                                << "\nexe=/bin/x\ncpus=4\nticks0=0\nns0=0\nticks1=1000000\n"
                                   "ns1=1000000\nhook_cost_ticks=0\n" << meta_extra;
  for (std::size_t i = 0; i < threads.size(); ++i) {
    std::ofstream out(dir / ("7." + std::to_string(100 + i) + ".events"), std::ios::binary);
    out.write(reinterpret_cast<const char*>(threads[i].data()),
              static_cast<std::streamsize>(threads[i].size() * sizeof(Event)));
  }
}
Event ev(EventType t, std::uint64_t ts, std::uint64_t obj = 0, std::uint64_t site = 0) {
  return Event::make(t, ts, obj, site);
}
using E = EventType;

}  // namespace

// ------------------------------------------------------------------ simulator

TEST(critical_sections_run_one_after_another) {
  std::vector<Op> t{lock(0), work(100), unlock(0)};
  CHECK_NEAR(total_us(program({t, t, t}, 1)), 300, 0.01);
}

TEST(different_locks_run_in_parallel) {
  CHECK_NEAR(total_us(program({{lock(0), work(100), unlock(0)}, {lock(1), work(100), unlock(1)}}, 2)),
             100, 0.01);
}

TEST(cores_limit_parallel_work) {
  std::vector<Op> t{work(50'000)};
  CHECK_NEAR(total_us(program({t, t, t, t}, 0), 4), 50'000, 1);
  CHECK_NEAR(total_us(program({t, t, t, t}, 0), 2), 100'000, 1);
  CHECK_NEAR(total_us(program({t, t, t, t}, 0), 1), 200'000, 1);
}

TEST(delays_do_not_use_a_core) {
  std::vector<Op> t{{OpKind::kDelay, 0, 0, 1000 * kUs}};
  CHECK_NEAR(total_us(program({t, t, t}, 0), 1), 1000, 0.01);
}

TEST(readers_share_and_writers_exclude) {
  std::vector<Op> r{{OpKind::kReadLock, 0, 0, 0}, work(100), unlock(0)};
  std::vector<Op> w{lock(0), work(100), unlock(0)};
  CHECK_NEAR(total_us(program({r, r, r}, 1)), 100, 0.01);
  CHECK_NEAR(total_us(program({r, r, w}, 1)), 200, 0.01);
}

TEST(recursive_lock_is_not_a_deadlock) {
  CHECK_NEAR(total_us(program({{lock(0), lock(0), work(10), unlock(0), work(10), unlock(0)},
                               {lock(0), work(10), unlock(0)}}, 1)), 30, 0.01);
}

TEST(wait_releases_the_mutex_and_needs_it_back) {
  // Thread 0 waits; thread 1 can only signal if the wait gave up the mutex.
  Program p = program({{lock(0), {OpKind::kWait, 0, 1, 0}, work(5), unlock(0)},
                       {work(50), lock(0), {OpKind::kSignal, 0, 0, 0}, work(20), unlock(0)}}, 1);
  p.signals = 1;
  CHECK_NEAR(total_us(p), 75, 0.01);
}

TEST(wait_is_skipped_when_the_signal_came_first) {
  Program p = program({{work(100), lock(0), {OpKind::kWait, 0, 1, 0}, unlock(0)},
                       {{OpKind::kSignal, 0, 0, 0}}}, 1);
  p.signals = 1;
  CHECK_NEAR(total_us(p), 100, 0.01);
}

TEST(barrier_waits_for_the_slowest) {
  Op b{OpKind::kBarrier, 0, 0, 0};
  Program p = program({{work(10), b, work(10)}, {work(80), b, work(10)}}, 0);
  p.barrier_sizes = {2};
  CHECK_NEAR(total_us(p), 90, 0.01);
}

TEST(create_and_join_order_threads) {
  Program p = program({{work(10), {OpKind::kCreate, 1, 0, 0}, {OpKind::kJoin, 1, 0, 0}, work(10)},
                       {work(100)}}, 0);
  p.started_by_create = {false, true};
  CHECK_NEAR(total_us(p), 120, 0.01);
  CHECK_NEAR(simulate(p, {}).workers_ns, 100 * kUs, 1);
}

TEST(a_real_deadlock_is_reported_not_hidden) {
  Program p = program({{lock(0), work(10), lock(1), unlock(1), unlock(0)},
                       {lock(1), work(10), lock(0), unlock(0), unlock(1)}}, 2);
  const SimResult r = simulate(p, {});
  CHECK(!r.finished);
  CHECK(r.stuck.find("2 thread(s)") != std::string::npos);
  const Prediction x = predict(p, {{Change::kShorten, 0, 0.5, 0}}, {});
  CHECK(!x.ok && !x.problem.empty());
}

TEST(try_lock_while_holding_cannot_deadlock) {
  Op try0{OpKind::kLock, 0, kAcquiredByTry, 0}, try1{OpKind::kLock, 1, kAcquiredByTry, 0};
  Program p = program({{lock(0), work(10), try1, work(1), unlock(1), unlock(0)},
                       {lock(1), work(10), try0, work(1), unlock(0), unlock(1)}}, 2);
  CHECK(simulate(p, {}).finished);
}

TEST(a_barging_thread_does_not_wake_sleepers) {
  // Thread 1 sleeps on the lock. Thread 0 releases (one wake-up), takes the lock again before
  // thread 1 is running, and its second release must not pay for another wake-up.
  Program p = program({{lock(0), work(100), unlock(0), lock(0), work(10), unlock(0)},
                       {work(1), lock(0), unlock(0)}}, 1);
  p.costs.wake_call_ns = 7 * kUs;
  p.costs.latency_ns = {50 * kUs};
  // 100 + 7 (wake) + 10 = 117 for thread 0; thread 1 wakes at 150.
  CHECK_NEAR(total_us(p), 150, 0.01);
}

TEST(same_seed_same_result) {
  std::vector<Op> t;
  for (int i = 0; i < 200; ++i) t.insert(t.end(), {lock(0), work(3), unlock(0), work(5)});
  Program p = program({t, t, t, t}, 1, 2);
  p.costs.latency_ns = {5 * kUs, 9 * kUs, 30 * kUs};
  CHECK(simulate(p, {}).total_ns == simulate(p, {}).total_ns);
}

// ------------------------------------------------------------------ what-if

TEST(shorten_scales_only_work_under_the_lock) {
  Program p = program({{work(10), lock(0), work(100), unlock(0), work(10)}}, 1);
  CHECK_NEAR(total_us(apply_change(p, {Change::kShorten, 0, 0.5, 0})), 70, 0.01);
}

TEST(move_out_keeps_the_work) {
  std::vector<Op> t{lock(0), work(100), unlock(0)};
  Program p = program({t, t}, 1);
  const Program moved = apply_change(p, {Change::kMoveOut, 0, 0.9, 0});
  CHECK_NEAR(total_us(moved, 1), 200, 0.01);  // same work on one core
  CHECK_NEAR(total_us(moved), 110, 0.01);     // 10 + 10 in turn, 90 in parallel
}

TEST(split_lets_sections_overlap) {
  std::vector<Op> t;
  for (int i = 0; i < 400; ++i) t.insert(t.end(), {lock(0), work(10), unlock(0)});
  Program p = program({t, t}, 1);
  const Prediction r = predict(p, {{Change::kSplit, 0, 0, 64}}, {});
  CHECK(r.ok);
  CHECK_NEAR(r.baseline_ns / 1000, 8000, 1);
  CHECK(r.speedup > 1.8 && r.speedup <= 2.0);
}

TEST(split_keeps_recursive_sections_on_one_part) {
  std::vector<Op> t;
  for (int i = 0; i < 50; ++i) t.insert(t.end(), {lock(0), lock(0), work(1), unlock(0), unlock(0)});
  const Program s = apply_change(program({t}, 1), {Change::kSplit, 0, 0, 8});
  for (std::size_t i = 0; i < t.size(); i += 5) {
    const auto& ops = s.threads[0];
    CHECK(ops[i].id == ops[i + 1].id && ops[i].id == ops[i + 3].id && ops[i].id == ops[i + 4].id);
  }
}

TEST(split_is_refused_for_a_condition_variable_mutex) {
  Program p = program({{lock(0), unlock(0)}}, 1);
  p.locks[0].has_condvar = true;
  CHECK(!why_not(p, {Change::kSplit, 0, 0, 4}).empty());
  CHECK(why_not(p, {Change::kShorten, 0, 0.5, 0}).empty());
  CHECK(!why_not(p, {Change::kShorten, 0, 1.5, 0}).empty());
  CHECK(!why_not(p, {Change::kShorten, 9, 0.5, 0}).empty());
}

TEST(the_most_awaited_lock_can_be_irrelevant) {
  // Threads 2 and 3 fight over lock 1 but finish early; threads 0 and 1 set the total.
  std::vector<Op> slow, busy;
  for (int i = 0; i < 100; ++i) slow.insert(slow.end(), {lock(0), work(20), unlock(0), work(30)});
  for (int i = 0; i < 10; ++i) busy.insert(busy.end(), {lock(1), work(150), unlock(1)});
  Program p = program({slow, slow, busy, busy}, 2);
  const SimResult r = simulate(p, {});
  CHECK(r.lock_wait_ns[1] > r.lock_wait_ns[0]);
  const auto x = predict_all(p, {{{Change::kShorten, 0, 0.5, 0}}, {{Change::kShorten, 1, 0.5, 0}}}, {});
  CHECK(x[0].speedup > 1.2);
  CHECK_NEAR(x[1].speedup, 1.0, 0.001);
}

TEST(paper_estimate_takes_the_tightest_limit) {
  std::vector<Op> t{lock(0), work(30), lock(0), work(10), unlock(0), unlock(0), work(60)};
  const Program p = program({t, t, t}, 1);
  CHECK_NEAR(paper_estimate_ns(p, 1) / 1000, 300, 0.01);  // cores
  CHECK_NEAR(paper_estimate_ns(p, 8) / 1000, 120, 0.01);  // lock: 3 x 40, counted once
  CHECK_NEAR(paper_estimate_ns(program({t}, 1), 8) / 1000, 100, 0.01);  // longest thread
}

// ------------------------------------------------------------------ trace

TEST(trace_becomes_work_and_locks) {
  TempDir d;
  write_trace(d.path, {{ev(E::kThreadStart, 100), ev(E::kLock, 1100, 0xA, 5), ev(E::kUnlock, 3100, 0xA),
                        ev(E::kThreadEnd, 4100)}});
  const Program p = build_program(read_trace(d.path));
  CHECK(p.threads.size() == 1 && p.locks.size() == 1);
  CHECK(p.locks[0].hold_ns == 2000 && p.locks[0].top_site == 5);
  CHECK_NEAR(total_us(p), 4, 0.001);
  CHECK(p.recorded_ns == 4000);
}

TEST(recorded_waiting_is_not_replayed_as_work) {
  TempDir d;
  write_trace(d.path,
              {{ev(E::kThreadStart, 0), ev(E::kLock, 0, 0xA), ev(E::kUnlock, 50'000, 0xA), ev(E::kThreadEnd, 50'000)},
               {ev(E::kThreadStart, 0), ev(E::kLockBegin, 10, 0xA), ev(E::kLockEnd, 60'000, 0xA),
                ev(E::kUnlock, 70'000, 0xA), ev(E::kThreadEnd, 70'000)}});
  const Program p = build_program(read_trace(d.path));
  CHECK(p.locks[0].contended == 1 && p.locks[0].wait_ns == 59'990);
  CHECK(p.compute_ns == 60'010);
}

TEST(sleep_under_a_lock_becomes_a_delay) {
  TempDir d;
  write_trace(d.path, {{ev(E::kThreadStart, 0), ev(E::kCheckpoint, 0, 0), ev(E::kLock, 1000, 0xA),
                        ev(E::kUnlock, 501'000, 0xA), ev(E::kCheckpoint, 502'000, 2000),
                        ev(E::kThreadEnd, 502'000)}});
  const Program p = build_program(read_trace(d.path));
  CHECK(p.unexplained_ns == 500'000);
  CHECK(p.compute_ns == 2000);
  CHECK_NEAR(total_us(p), 502, 0.01);
}

TEST(preemption_is_dropped) {
  TempDir d;
  write_trace(d.path, {{ev(E::kThreadStart, 0), ev(E::kCheckpoint, 0, 0, 0),
                        ev(E::kCheckpoint, 900'000, 400'000, 500'000), ev(E::kThreadEnd, 900'000)}});
  const Program p = build_program(read_trace(d.path));
  CHECK(p.unexplained_ns == 0 && p.compute_ns == 400'000);
}

TEST(waits_are_matched_to_signals) {
  TempDir d;
  write_trace(d.path, {{ev(E::kThreadStart, 0), ev(E::kLock, 10, 0xA), ev(E::kCondWaitBegin, 20, 0xA),
                        ev(E::kCondWaitCond, 20, 0xC), ev(E::kCondWaitEnd, 9000, 0xA),
                        ev(E::kUnlock, 9010, 0xA), ev(E::kThreadEnd, 9020)},
                       {ev(E::kThreadStart, 0), ev(E::kCondSignal, 5000, 0xC), ev(E::kThreadEnd, 5010)}});
  const Program p = build_program(read_trace(d.path));
  CHECK(p.signals == 1 && p.unmatched_waits == 0);
  CHECK(p.locks[0].has_condvar);
  bool found = false;
  for (const Op& op : p.threads[0]) found |= op.kind == OpKind::kWait && op.arg == 1;
  for (const Op& op : p.threads[1]) found |= op.kind == OpKind::kWait && op.arg == 1;
  CHECK(found);
  CHECK(simulate(p, {}).finished);
}

TEST(bad_traces_are_rejected) {
  TempDir empty;
  CHECK_THROWS(read_trace(empty.path));
  CHECK_THROWS(read_trace(empty.path / "missing"));
  TempDir no_meta;
  std::ofstream(no_meta.path / "7.100.events") << std::string(24, '\1');
  CHECK_THROWS(read_trace(no_meta.path));
  TempDir truncated;
  write_trace(truncated.path, {{ev(E::kThreadStart, 0)}});
  std::ofstream(truncated.path / "7.100.events", std::ios::app) << "xyz";
  CHECK_THROWS(read_trace(truncated.path));
  TempDir corrupt;
  write_trace(corrupt.path, {{ev(E::kThreadStart, 0), ev(static_cast<E>(200), 5)}});
  CHECK_THROWS(read_trace(corrupt.path));
  TempDir version;
  write_trace(version.path, {{ev(E::kThreadStart, 0)}}, "version=999\n");
  CHECK_THROWS(read_trace(version.path));
}

TEST(html_escapes_names_from_the_program) {
  TempDir d;
  Program p = program({{lock(0), work(10), unlock(0)}}, 1);
  p.groups[0] = "</script><b>\"x\"";
  write_html(p, 0, d.path / "out.html", 0);
  std::ifstream in(d.path / "out.html");
  const std::string s((std::istreambuf_iterator<char>(in)), {});
  CHECK(s.find("</script><b>") == std::string::npos);
  CHECK(s.find("\\u003c/script") != std::string::npos);
}

int main() { return testing::run_all(); }
