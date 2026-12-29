// Edits a program the way a lock fix would, so that replaying it shows the fix's effect.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "program.h"
#include "simulator.h"

namespace lockwhatif {

struct Change {
  enum Kind { kShorten, kMoveOut, kSplit } kind = kShorten;
  std::uint32_t group = 0;
  double amount = 0.5;    // kShorten, kMoveOut: fraction of the hold time that goes away
  std::uint32_t ways = 4; // kSplit
};

// Returns why the change makes no sense for this lock, or "" if it does.
std::string why_not(const Program& program, const Change& change);

// kShorten: the work under the lock gets cheaper.
// kMoveOut: the same work happens, but right after the lock is released.
// kSplit:   each critical section takes one of `ways` locks, chosen at random.
Program apply_change(const Program& program, const Change& change, std::uint64_t seed = 1);

// The shortest time the work could take if threads never got in each other's way beyond three
// limits: the cores, the busiest lock, and the longest thread. This is the estimate one makes
// on paper, kept as a yardstick for the simulator.
double paper_estimate_ns(const Program& program, int cores);

struct Prediction {
  bool ok = false;
  std::string problem;
  double baseline_ns = 0;  // median over seeds
  double changed_ns = 0;
  double speedup = 1;      // median over seeds
  double low = 1, high = 1;
  double paper_speedup = 1;  // the same ratio from paper_estimate_ns
};

enum class Metric { kTotal, kWorkers };

struct PredictOptions {
  int cores = 0;
  int seeds = 5;
  Metric metric = Metric::kTotal;
};

Prediction predict(const Program& program, const std::vector<Change>& changes,
                   const PredictOptions& options);

// Several independent predictions; replays run in parallel and share the unchanged baseline.
std::vector<Prediction> predict_all(const Program& program,
                                    const std::vector<std::vector<Change>>& scenarios,
                                    const PredictOptions& options);

}  // namespace lockwhatif
