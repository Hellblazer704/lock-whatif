#include <algorithm>
#include <charconv>
#include <cstdio>
#include <future>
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
  const double off = recorded > 0 ? (replay_ns / recorded - 1) * 100 : 0;
  std::printf("Replay without changes: %s, recorded: %s (%+.1f%%)\n", ms(replay_ns).c_str(),
              ms(recorded).c_str(), off);
  if (off > 10 || off < -10)
    std::printf("  warning: the replay does not reproduce this run well; treat predictions as rough\n");
  const auto busy = static_cast<double>(p.compute_ns + p.unexplained_ns);
  if (busy > 0 && static_cast<double>(p.unexplained_ns) > 0.1 * busy)
    std::printf("  note: %s off the CPU has no recorded cause (sleep, I/O, atomics or futexes); it is\n"
                "  replayed unchanged\n", ms(static_cast<double>(p.unexplained_ns)).c_str());
  if (p.dropped > 0)
    std::printf("  warning: %llu events were dropped; the trace is incomplete\n",
                static_cast<unsigned long long>(p.dropped));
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
    std::future<Prediction> half, split, gone;
  };
  std::vector<Row> rows;
  for (std::size_t i = 0; i < stats.size() && rows.size() < static_cast<std::size_t>(options.top); ++i) {
    const std::uint32_t g = stats[i].group;
    auto ask = [&](Change c) {
      return std::async(std::launch::async,
                        [&p, c, o = options.predict] { return predict(p, {c}, o); });
    };
    Row r{i + 1, stats[i], ask({Change::kShorten, g, 0.5, 0}), ask({Change::kSplit, g, 0, 8}),
          ask({Change::kShorten, g, 1.0, 0})};
    rows.push_back(std::move(r));
    rows.back().half.wait();
    rows.back().split.wait();
    rows.back().gone.wait();
  }

  std::printf("%s: %zu threads, %d cores, %llu lock events\n", p.exe.c_str(), p.threads.size(),
              options.predict.cores > 0 ? options.predict.cores : p.cpus,
              static_cast<unsigned long long>(p.events));
  double replay = 0;
  std::vector<std::string> lines;
  struct Best { double gain; std::string name; std::size_t rank; } best{0, "", 0};
  std::string why;
  for (Row& r : rows) {
    const Prediction half = r.half.get(), split = r.split.get(), gone = r.gone.get();
    if (half.ok) replay = half.baseline_ns;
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
    if (half.ok && half.speedup > best.gain) best = {half.speedup, name, r.rank};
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
  std::printf("\n%50s %10s %7s  %s\n", "", "", "", "predicted program speedup if");
  std::printf("%3s  %-44s %10s %7s  %8s %8s %8s\n", "#", "lock", "waited", "busy", "held 1/2",
              "split 8", "held 0");
  for (const auto& l : lines) std::printf("%s\n", l.c_str());
  if (!why.empty()) std::printf("\n-: not predicted. First reason: %s\n", why.c_str());
  if (best.gain >= 1.02)
    std::printf("\nHalving the hold time of #%zu (%s) helps most%s.\n", best.rank, best.name.c_str(),
                best.rank == 1 ? "" : ", although threads wait longer for #1");
  else
    std::printf("\nNo single lock limits this program: halving any hold time gains under 2%%.\n");
  if (!options.html.empty()) {
    write_html(p, options.html, options.predict.cores);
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
  print_quality(p, r.baseline_ns, options.metric);
  return 0;
}

}  // namespace lockwhatif
