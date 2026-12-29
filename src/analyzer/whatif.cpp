#include "whatif.h"

#include <algorithm>
#include <random>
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

Prediction predict(const Program& program, const std::vector<Change>& changes,
                   const PredictOptions& options) {
  Prediction out;
  for (const Change& c : changes) {
    if (out.problem = why_not(program, c); !out.problem.empty()) return out;
  }
  std::vector<double> before, after, ratio;
  for (int s = 1; s <= options.seeds; ++s) {
    SimOptions sim;
    sim.cores = options.cores;
    sim.seed = static_cast<std::uint64_t>(s);
    const SimResult a = simulate(program, sim);
    Program edited = program;
    for (const Change& c : changes) edited = apply_change(edited, c, sim.seed);
    const SimResult b = simulate(edited, sim);
    for (const SimResult* r : {&a, &b}) {
      if (!r->finished) {
        out.problem = r->stuck;
        return out;
      }
    }
    const bool workers = options.metric == Metric::kWorkers;
    const auto x = static_cast<double>(workers ? a.workers_ns : a.total_ns);
    const auto y = static_cast<double>(workers ? b.workers_ns : b.total_ns);
    if (x <= 0 || y <= 0) {
      out.problem = "nothing to measure: the program started no threads";
      return out;
    }
    before.push_back(x);
    after.push_back(y);
    ratio.push_back(x / y);
  }
  out.ok = true;
  out.baseline_ns = median(before);
  out.changed_ns = median(after);
  out.speedup = median(ratio);
  out.low = *std::min_element(ratio.begin(), ratio.end());
  out.high = *std::max_element(ratio.begin(), ratio.end());
  return out;
}

}  // namespace lockwhatif
