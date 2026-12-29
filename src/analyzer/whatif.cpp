#include "whatif.h"

#include <algorithm>
#include <atomic>
#include <random>
#include <thread>
#include <unordered_map>

namespace lockwhatif {

std::string why_not(const Program& program, const Change& change) {
  if (change.group >= program.groups.size()) return "no such lock";
  if (change.kind != Change::kSplit) {
    if (!(change.amount > 0 && change.amount <= 1)) return "the amount must be above 0% and at most 100%";
    return "";
  }
  if (change.ways < 2) return "a lock must be split at least 2 ways";
  for (const LockInfo& l : program.locks) {
    if (l.group == change.group && l.has_condvar)
      return "a condition variable is tied to this lock, so it cannot simply be split";
  }
  return "";
}

namespace {

Program shorten(const Program& in, const Change& c, bool keep_work) {
  Program out = in;
  for (auto& ops : out.threads) {
    std::vector<Op> edited;
    edited.reserve(ops.size());
    std::uint32_t depth = 0;
    std::uint64_t owed_cpu = 0, owed_delay = 0;
    for (Op op : ops) {
      const bool on_lock = (op.kind == OpKind::kLock || op.kind == OpKind::kReadLock ||
                            op.kind == OpKind::kUnlock) &&
                           in.locks[op.id].group == c.group;
      if (depth > 0 && (op.kind == OpKind::kCompute || op.kind == OpKind::kDelay)) {
        const auto cut = static_cast<std::uint64_t>(static_cast<double>(op.ns) * c.amount);
        op.ns -= cut;
        (op.kind == OpKind::kCompute ? owed_cpu : owed_delay) += cut;
      }
      if (on_lock && op.kind != OpKind::kUnlock) ++depth;
      edited.push_back(op);
      if (on_lock && op.kind == OpKind::kUnlock && depth > 0 && --depth == 0) {
        if (keep_work) {
          if (owed_cpu > 0) edited.push_back({OpKind::kCompute, 0, 0, owed_cpu});
          if (owed_delay > 0) edited.push_back({OpKind::kDelay, 0, 0, owed_delay});
        }
        owed_cpu = owed_delay = 0;
      }
    }
    ops = std::move(edited);
  }
  return out;
}

Program split(const Program& in, const Change& c, std::uint64_t seed) {
  Program out = in;
  std::vector<std::uint32_t> first_part(in.locks.size(), 0);
  for (std::uint32_t i = 0; i < in.locks.size(); ++i) {
    if (in.locks[i].group != c.group) continue;
    first_part[i] = static_cast<std::uint32_t>(out.locks.size());
    for (std::uint32_t k = 1; k < c.ways; ++k) out.locks.push_back(in.locks[i]);
  }
  std::mt19937_64 rng(seed * 7919);
  for (auto& ops : out.threads) {
    // A lock taken again while held is the same part: that is what recursion means.
    std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> held;
    for (Op& op : ops) {
      if (op.kind != OpKind::kLock && op.kind != OpKind::kReadLock && op.kind != OpKind::kUnlock)
        continue;
      if (in.locks[op.id].group != c.group) continue;
      auto& [part, depth] = held[op.id];
      if (op.kind == OpKind::kUnlock) {
        if (depth > 0) --depth;
      } else if (depth++ == 0) {
        part = static_cast<std::uint32_t>(rng() % c.ways);
      }
      if (part > 0) op.id = first_part[op.id] + part - 1;
    }
  }
  return out;
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  const std::size_t m = v.size() / 2;
  return v.size() % 2 == 1 ? v[m] : (v[m - 1] + v[m]) / 2;
}

}  // namespace

Program apply_change(const Program& program, const Change& change, std::uint64_t seed) {
  switch (change.kind) {
    case Change::kShorten: return shorten(program, change, false);
    case Change::kMoveOut: return shorten(program, change, true);
    case Change::kSplit: return split(program, change, seed);
  }
  return program;
}

double paper_estimate_ns(const Program& program, int cores) {
  double work = 0, longest = 0;
  std::vector<double> held(program.locks.size(), 0);
  for (const auto& ops : program.threads) {
    double path = 0;
    std::vector<std::uint32_t> holding;
    for (const Op& op : ops) {
      const auto ns = static_cast<double>(op.ns);
      if (op.kind == OpKind::kCompute || op.kind == OpKind::kDelay) {
        if (op.kind == OpKind::kCompute) work += ns;
        path += ns;
        for (std::size_t i = 0; i < holding.size(); ++i)
          if (std::find(holding.begin(), holding.begin() + static_cast<std::ptrdiff_t>(i),
                        holding[i]) == holding.begin() + static_cast<std::ptrdiff_t>(i))
            held[holding[i]] += ns;
      } else if (op.kind == OpKind::kLock) {
        holding.push_back(op.id);
      } else if (op.kind == OpKind::kUnlock) {
        auto it = std::find(holding.rbegin(), holding.rend(), op.id);
        if (it != holding.rend()) holding.erase(std::next(it).base());
      }
    }
    longest = std::max(longest, path);
  }
  double t = std::max(longest, work / (cores > 0 ? cores : program.cpus));
  for (double h : held) t = std::max(t, h);
  return t;
}

Prediction predict(const Program& program, const std::vector<Change>& changes,
                   const PredictOptions& options) {
  Prediction p = predict_all(program, {changes}, options)[0];
  if (p.ok) {
    Program edited = program;
    for (const Change& c : changes) edited = apply_change(edited, c, 1);
    const double after = paper_estimate_ns(edited, options.cores);
    if (after > 0) p.paper_speedup = paper_estimate_ns(program, options.cores) / after;
  }
  return p;
}

std::vector<Prediction> predict_all(const Program& program,
                                    const std::vector<std::vector<Change>>& scenarios,
                                    const PredictOptions& options) {
  const auto seeds = static_cast<std::size_t>(options.seeds);
  std::vector<Prediction> out(scenarios.size());
  // One row per scenario plus the baseline in row 0; one column per seed.
  struct Run {
    double ns = 0;
    std::string stuck;
  };
  std::vector<std::vector<Run>> runs(scenarios.size() + 1, std::vector<Run>(seeds));
  std::vector<std::pair<std::size_t, std::size_t>> jobs;
  for (std::size_t s = 0; s < seeds; ++s) jobs.emplace_back(0, s);
  for (std::size_t i = 0; i < scenarios.size(); ++i) {
    for (const Change& c : scenarios[i])
      if (out[i].problem.empty()) out[i].problem = why_not(program, c);
    if (out[i].problem.empty())
      for (std::size_t s = 0; s < seeds; ++s) jobs.emplace_back(i + 1, s);
  }
  std::atomic<std::size_t> next{0};
  auto worker = [&] {
    for (std::size_t j; (j = next.fetch_add(1)) < jobs.size();) {
      const auto [row, s] = jobs[j];
      SimOptions sim;
      sim.cores = options.cores;
      sim.seed = s + 1;
      SimResult r;
      if (row == 0) {
        r = simulate(program, sim);
      } else {
        const auto& changes = scenarios[row - 1];
        Program edited = apply_change(program, changes.at(0), sim.seed);
        for (std::size_t c = 1; c < changes.size(); ++c)
          edited = apply_change(edited, changes[c], sim.seed);
        r = simulate(edited, sim);
      }
      runs[row][s] = {static_cast<double>(options.metric == Metric::kWorkers ? r.workers_ns
                                                                             : r.total_ns),
                      r.finished ? "" : r.stuck};
    }
  };
  {
    std::vector<std::jthread> pool;
    const std::size_t n = std::min<std::size_t>(
        {jobs.size(), std::max(1u, std::thread::hardware_concurrency()), 16});
    for (std::size_t i = 1; i < n; ++i) pool.emplace_back(worker);
    worker();
  }

  for (std::size_t i = 0; i < scenarios.size(); ++i) {
    Prediction& p = out[i];
    std::vector<double> before, after, ratio;
    for (std::size_t s = 0; s < seeds && p.problem.empty(); ++s) {
      const Run &a = runs[0][s], &b = runs[i + 1][s];
      if (!a.stuck.empty() || !b.stuck.empty()) {
        p.problem = a.stuck.empty() ? b.stuck : a.stuck;
      } else if (a.ns <= 0 || b.ns <= 0) {
        p.problem = "nothing to measure: the program started no threads";
      } else {
        before.push_back(a.ns);
        after.push_back(b.ns);
        ratio.push_back(a.ns / b.ns);
      }
    }
    if (!p.problem.empty()) continue;
    p.ok = true;
    p.baseline_ns = median(before);
    p.changed_ns = median(after);
    p.speedup = median(ratio);
    p.low = *std::min_element(ratio.begin(), ratio.end());
    p.high = *std::max_element(ratio.begin(), ratio.end());
  }
  return out;
}

}  // namespace lockwhatif
