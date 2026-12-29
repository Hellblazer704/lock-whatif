// Predict, then make the change for real and measure it.
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>

#include "../common/clock.h"
#include "commands.h"

extern char** environ;

namespace lockwhatif {
namespace fs = std::filesystem;
namespace {

struct Case {
  const char* name;
  const char* lock;
  Change change;
  const char* what;
};

// The amounts follow from the workload sources: work removed / work under the lock.
const std::vector<Case>& cases() {
  static const std::vector<Case> all = {
      {"cache", "cache_locks", {Change::kSplit, 0, 0, 16}, "split 16 ways"},
      {"logger", "log_lock", {Change::kMoveOut, 0, 0.98, 0}, "format outside the lock"},
      {"queue", "queue_lock", {Change::kMoveOut, 0, 0.97, 0}, "parse outside the lock"},
      {"bank", "account_locks", {Change::kSplit, 0, 0, 32}, "lock per account"},
      {"phases", "reduce_lock", {Change::kShorten, 0, 0.8, 0}, "80% less work held"},
      {"decoy", "index_lock", {Change::kMoveOut, 0, 0.9, 0}, "index outside the lock"},
      {"stripes", "stripes", {Change::kSplit, 0, 0, 8}, "split 8 ways"},
      {"blocking", "flush_lock", {Change::kMoveOut, 0, 0.98, 0}, "block outside the lock"},
  };
  return all;
}

double run_ms(const std::string& exe, const char* name, const char* variant) {
  char* argv[] = {const_cast<char*>(exe.c_str()), const_cast<char*>(name),
                  const_cast<char*>(variant), nullptr};
  const std::uint64_t begin = mono_ns();
  pid_t pid = 0;
  int status = 0;
  if (posix_spawn(&pid, exe.c_str(), nullptr, nullptr, argv, environ) != 0 ||
      waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    throw std::runtime_error(std::string("workload failed: ") + name);
  return static_cast<double>(mono_ns() - begin) / 1e6;
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  const std::size_t m = v.size() / 2;
  return v.size() % 2 == 1 ? v[m] : (v[m - 1] + v[m]) / 2;
}

std::string cpu_model() {
  std::ifstream in("/proc/cpuinfo");
  for (std::string l; std::getline(in, l);)
    if (l.starts_with("model name")) return l.substr(l.find(':') + 2);
  return "unknown CPU";
}

}  // namespace

int validate(const ValidateOptions& options) {
  const std::string exe =
      (fs::read_symlink("/proc/self/exe").parent_path() / "lwi-workloads").string();
  if (!fs::exists(exe)) throw std::runtime_error("lwi-workloads is not installed next to lock-whatif");
  std::vector<Case> chosen;
  for (const Case& c : cases())
    if (options.names.empty() ||
        std::find(options.names.begin(), options.names.end(), c.name) != options.names.end())
      chosen.push_back(c);
  if (chosen.empty() || (!options.names.empty() && chosen.size() != options.names.size()))
    throw std::invalid_argument("unknown workload name");

  const fs::path tmp = fs::temp_directory_path() / ("lock-whatif-validate." + std::to_string(getpid()));
  const long cores = sysconf(_SC_NPROCESSORS_ONLN);
  std::printf("%s, %ld cores, %d runs each\n\n", cpu_model().c_str(), cores, options.runs);
  std::printf("%-9s %-24s %9s %9s %9s %7s %8s\n", "program", "change", "before", "predicted",
              "measured", "error", "record");
  std::string json = "{\n  \"cpu\": \"" + cpu_model() + "\",\n  \"cores\": " +
                     std::to_string(cores) + ",\n  \"runs\": " + std::to_string(options.runs) +
                     ",\n  \"results\": [";
  double sum = 0, worst = 0;
  const char* worst_name = "";
  for (std::size_t i = 0; i < chosen.size(); ++i) {
    const Case& c = chosen[i];
    std::vector<double> before, after, predicted, replay, recorded;
    for (int r = 0; r < options.runs; ++r) {  // interleaved, so drift hits both alike
      before.push_back(run_ms(exe, c.name, "before"));
      after.push_back(run_ms(exe, c.name, "after"));
      if (r % 2 == 0 && predicted.size() < 3) {
        if (record(tmp, {exe, c.name, "before"}, true) != 0)
          throw std::runtime_error(std::string("recording failed: ") + c.name);
        const Program p = load(tmp, 0);
        Change change = c.change;
        change.group = find_group(p, c.lock);
        const Prediction x = predict(p, {change}, {});
        if (!x.ok) throw std::runtime_error(std::string(c.name) + ": " + x.problem);
        predicted.push_back(x.speedup);
        replay.push_back(x.baseline_ns / 1e6);
        recorded.push_back(static_cast<double>(p.recorded_ns) / 1e6);
      }
    }
    std::error_code ignored;
    fs::remove_all(tmp, ignored);
    const double real = median(before) / median(after), guess = median(predicted);
    const double error = (guess / real - 1) * 100;
    const double overhead = (median(recorded) / median(before) - 1) * 100;
    sum += std::fabs(error);
    if (std::fabs(error) > std::fabs(worst)) {
      worst = error;
      worst_name = c.name;
    }
    std::printf("%-9s %-24s %6.0f ms %8.2fx %8.2fx %+6.1f%% %+7.1f%%\n", c.name, c.what,
                median(before), guess, real, error, overhead);
    std::fflush(stdout);
    char row[640];
    std::snprintf(row, sizeof row,
                  "%s\n    {\"program\": \"%s\", \"change\": \"%s\", \"before_ms\": %.2f, "
                  "\"before_min_ms\": %.2f, \"before_max_ms\": %.2f, \"after_ms\": %.2f, "
                  "\"after_min_ms\": %.2f, \"after_max_ms\": %.2f, \"replay_ms\": %.2f, "
                  "\"recorded_ms\": %.2f, \"predicted\": %.4f, \"measured\": %.4f, "
                  "\"error_pct\": %.2f}",
                  i == 0 ? "" : ",", c.name, c.what, median(before),
                  *std::min_element(before.begin(), before.end()),
                  *std::max_element(before.begin(), before.end()), median(after),
                  *std::min_element(after.begin(), after.end()),
                  *std::max_element(after.begin(), after.end()), median(replay), median(recorded),
                  guess, real, error);
    json += row;
  }
  const double mean = sum / static_cast<double>(chosen.size());
  std::printf("\nmean error %.1f%%, worst %+.1f%% (%s)\n", mean, worst, worst_name);
  std::printf("error: predicted against measured speedup. record: slowdown while recording.\n");
  if (!options.json.empty()) {
    char tail[96];
    std::snprintf(tail, sizeof tail, "\n  ],\n  \"mean_abs_error_pct\": %.2f,\n  \"worst_error_pct\": %.2f\n}\n",
                  mean, worst);
    std::ofstream out(options.json);
    out << json << tail;
    if (!out) throw std::runtime_error("cannot write " + options.json.string());
  }
  return 0;
}

}  // namespace lockwhatif
