#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "../analyzer/html.h"
#include "commands.h"

namespace lockwhatif {
namespace {

struct GroupStats {
  std::uint32_t group = 0;
  std::uint64_t locks = 0, acquisitions = 0, contended = 0, wait_ns = 0, hold_ns = 0;
};

std::vector<GroupStats> group_stats(const Program& p) {
  std::vector<GroupStats> out(p.groups.size());
  for (std::uint32_t g = 0; g < out.size(); ++g) out[g].group = g;
  for (const LockInfo& l : p.locks) {
    GroupStats& s = out[l.group];
    ++s.locks;
    s.acquisitions += l.acquisitions;
    s.contended += l.contended;
    s.wait_ns += l.wait_ns;
    s.hold_ns += l.hold_ns;
  }
  // Rank numbers must not depend on --cores or --metric, so they follow recorded wait time.
  std::stable_sort(out.begin(), out.end(), [](const GroupStats& a, const GroupStats& b) {
    return a.wait_ns != b.wait_ns ? a.wait_ns > b.wait_ns : a.hold_ns > b.hold_ns;
  });
  return out;
}

std::string ms(double ns) {
  char b[32];
  std::snprintf(b, sizeof b, "%.1f ms", ns / 1e6);
  return b;
}

std::string clip(const std::string& s, std::size_t n) {
  return s.size() <= n ? s : s.substr(0, n - 3) + "...";
}

void print_quality(const Program& p, double replay_ns, Metric metric) {
  const auto recorded =
      static_cast<double>(metric == Metric::kTotal ? p.recorded_ns : p.recorded_workers_ns);
  // The replay leaves out what recording itself cost, so compare it with the recorded time
  // minus the recorder's share of the CPU time.
  const auto hooks = static_cast<double>(p.hook_ns);
  const double share = hooks > 0 ? hooks / (hooks + static_cast<double>(p.compute_ns)) : 0;
  const double expected = recorded * (1 - share);
  const double off = expected > 0 ? (replay_ns / expected - 1) * 100 : 0;
  std::printf("Replay without changes: %s, recorded: %s (%+.1f%%)", ms(replay_ns).c_str(),
              ms(expected).c_str(), off);
  if (share > 0.01) std::printf(", after taking off %.0f%% recording overhead", share * 100);
  std::printf("\n");
  if (std::getenv("LOCK_WHATIF_DEBUG") != nullptr) {
    const auto& v = p.costs.latency_ns;
    std::printf("  costs: retry %llu empty wake %llu wake %llu latency p5 %llu p50 %llu p95 %llu (%zu samples)\n",
                (unsigned long long)p.costs.retry_ns,
                (unsigned long long)p.costs.empty_wake_ns, (unsigned long long)p.costs.wake_call_ns,
                (unsigned long long)v[v.size() / 20], (unsigned long long)v[v.size() / 2],
                (unsigned long long)v[v.size() * 19 / 20], v.size());
  }
  if (off > 10 || off < -10)
    std::printf("  warning: the replay does not reproduce this run well; treat predictions as rough\n");
  if (share > 0.05)
    std::printf("  warning: this program locks so often that recording it changed its timing; its\n"
                "  locks look more contended here than they are\n");
  const auto busy = static_cast<double>(p.compute_ns + p.unexplained_ns);
  if (busy > 0 && static_cast<double>(p.unexplained_ns) > 0.1 * busy)
    std::printf("  note: %s off the CPU has no recorded cause (sleep, I/O, atomics or futexes); it is\n"
                "  replayed unchanged\n", ms(static_cast<double>(p.unexplained_ns)).c_str());
  if (p.dropped > 0)
    std::printf("  warning: %llu events were dropped; the trace is incomplete\n",
                static_cast<unsigned long long>(p.dropped));
}

// Recording adds a few tens of ns to each critical section. For sections this short that alone
// changes how often threads collide, and the replay inherits the change.
bool very_short(const GroupStats& s) {
  return s.contended * 50 >= s.acquisitions && s.acquisitions > 0 && s.hold_ns / s.acquisitions < 1000;
}

void warn_if_short(const std::string& which) {
  if (which.empty()) return;
  std::printf("  warning: held for under 1 us on average: %s. Recording and cache effects distort\n"
              "  locks this short, so expect larger errors for them\n", which.c_str());
}

}  // namespace

std::uint32_t find_group(const Program& p, const std::string& text) {
  const auto stats = group_stats(p);
  std::size_t rank = 0;
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), rank);
  if (ec == std::errc() && end == text.data() + text.size()) {
    if (rank < 1 || rank > stats.size())
      throw std::invalid_argument("there is no lock number " + text);
    return stats[rank - 1].group;
  }
  std::vector<std::uint32_t> found;
  for (std::uint32_t g = 0; g < p.groups.size(); ++g) {
    if (p.groups[g] == text) return g;
    if (p.groups[g].find(text) != std::string::npos) found.push_back(g);
  }
  if (found.empty()) throw std::invalid_argument("no lock matches '" + text + "'");
  if (found.size() > 1)
    throw std::invalid_argument("'" + text + "' matches " + std::to_string(found.size()) +
                                " locks, for example '" + p.groups[found[0]] + "' and '" +
                                p.groups[found[1]] + "'");
  return found[0];
}

int print_report(const Program& p, const ReportOptions& options) {
  const auto stats = group_stats(p);
  if (stats.empty()) {
    std::printf("The program took no pthread locks.\n");
    return 0;
  }
  struct Row {
    std::size_t rank;
    GroupStats s;
    std::size_t first_scenario;  // 0 = too little lock activity to matter
  };
  std::vector<Row> rows;
  std::vector<std::vector<Change>> scenarios{{}};
  for (std::size_t i = 0; i < stats.size() && i < static_cast<std::size_t>(options.top); ++i) {
    const GroupStats& s = stats[i];
    // Time spent holding or awaiting a lock bounds what fixing it can give back.
    if (i > 0 && static_cast<double>(s.wait_ns + s.hold_ns) <
                     0.002 * static_cast<double>(p.recorded_ns)) {
      rows.push_back({i + 1, s, 0});
      continue;
    }
    rows.push_back({i + 1, s, scenarios.size()});
    scenarios.push_back({{Change::kMoveOut, s.group, 0.5, 0}});
    scenarios.push_back({{Change::kSplit, s.group, 0, 8}});
    scenarios.push_back({{Change::kMoveOut, s.group, 1.0, 0}});
  }
  scenarios.erase(scenarios.begin());
  for (Row& r : rows)
    if (r.first_scenario > 0) --r.first_scenario;
    else r.first_scenario = scenarios.size();
  PredictOptions predict_options = options.predict;
  predict_options.seeds = 3;
  const std::vector<Prediction> predictions = predict_all(p, scenarios, predict_options);

  std::printf("%s: %zu threads, %d cores, %llu lock events\n", p.exe.c_str(), p.threads.size(),
              options.predict.cores > 0 ? options.predict.cores : p.cpus,
              static_cast<unsigned long long>(p.events));
  double replay = 0;
  std::vector<std::string> lines;
  struct Best { double gain; std::string name; std::size_t rank; std::uint32_t group; } best{0, "", 0, 0};
  std::string why;
  for (Row& r : rows) {
    Prediction half, split, gone;
    if (r.first_scenario < scenarios.size()) {
      half = predictions[r.first_scenario];
      split = predictions[r.first_scenario + 1];
      gone = predictions[r.first_scenario + 2];
    } else {
      half.ok = split.ok = gone.ok = true;
    }
    if (half.ok && half.baseline_ns > 0) replay = half.baseline_ns;
    auto cell = [&](const Prediction& x) {
      if (!x.ok) {
        if (why.empty()) why = x.problem;
        return std::string("-");
      }
      char b[16];
      std::snprintf(b, sizeof b, "%.2fx", x.speedup);
      return std::string(b);
    };
    std::string name = p.groups[r.s.group];
    if (r.s.locks > 1) name += " [" + std::to_string(r.s.locks) + " locks]";
    if (half.ok && half.speedup > best.gain) best = {half.speedup, name, r.rank, r.s.group};
    char line[512];
    std::snprintf(line, sizeof line, "%3zu  %-44s %10s %6.1f%%  %8s %8s %8s", r.rank,
                  clip(name, 44).c_str(), ms(static_cast<double>(r.s.wait_ns)).c_str(),
                  r.s.acquisitions > 0
                      ? 100.0 * static_cast<double>(r.s.contended) / static_cast<double>(r.s.acquisitions)
                      : 0.0,
                  cell(half).c_str(), cell(split).c_str(), cell(gone).c_str());
    lines.emplace_back(line);
  }
  print_quality(p, replay, options.predict.metric);
  std::string short_ones;
  for (const Row& r : rows)
    if (very_short(r.s)) short_ones += (short_ones.empty() ? "#" : ", #") + std::to_string(r.rank);
  warn_if_short(short_ones);
  std::printf("\n%50s %10s %7s  %s\n", "", "", "", "predicted program speedup if");
  std::printf("%3s  %-44s %10s %7s  %8s %8s %8s\n", "#", "lock", "waited", "busy", "1/2 out",
              "split 8", "all out");
  for (const auto& l : lines) std::printf("%s\n", l.c_str());
  if (!why.empty()) std::printf("\n-: not predicted. First reason: %s\n", why.c_str());
  if (best.gain >= 1.02)
    std::printf("\nMoving work out of #%zu (%s) helps most%s.\n", best.rank, best.name.c_str(),
                best.rank == 1 ? "" : ", although threads wait longer for #1");
  else
    std::printf("\nNo single lock limits this program: moving half the work out of any of them gains under 2%%.\n");
  if (!options.html.empty()) {
    write_html(p, best.group, options.html, options.predict.cores);
    std::printf("Timeline written to %s\n", options.html.string().c_str());
  }
  return 0;
}

int print_prediction(const Program& p, const std::vector<Change>& changes,
                     const PredictOptions& options) {
  for (const Change& c : changes) {
    const char* name = p.groups[c.group].c_str();
    if (c.kind == Change::kSplit)
      std::printf("If \"%s\" were split %u ways\n", name, c.ways);
    else
      std::printf("If %.0f%% of the work under \"%s\" %s\n", c.amount * 100, name,
                  c.kind == Change::kShorten ? "went away" : "moved out of the lock");
  }
  const Prediction r = predict(p, changes, options);
  if (!r.ok) {
    std::fprintf(stderr, "lock-whatif: no prediction: %s\n", r.problem.c_str());
    return 1;
  }
  std::printf("Predicted speedup: %.2fx (%.2f to %.2f over %d replays), %s -> %s\n", r.speedup, r.low,
              r.high, options.seeds, ms(r.baseline_ns).c_str(), ms(r.changed_ns).c_str());
  if (options.metric == Metric::kTotal)
    std::printf("Estimate without simulating (cores, busiest lock, longest thread): %.2fx\n",
                r.paper_speedup);
  print_quality(p, r.baseline_ns, options.metric);
  for (const GroupStats& s : group_stats(p))
    for (const Change& c : changes)
      if (c.group == s.group && very_short(s)) warn_if_short("\"" + p.groups[s.group] + "\"");
  return 0;
}

}  // namespace lockwhatif
