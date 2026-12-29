#include <fcntl.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../analyzer/symbols.h"
#include "../analyzer/trace.h"
#include "../analyzer/whatif.h"
#include "../common/clock.h"
#include "commands.h"

namespace lockwhatif {
namespace fs = std::filesystem;

namespace {

constexpr const char* kUsage = R"(lock-whatif: how much faster would the program get if this lock were fixed?

  lock-whatif record [-o DIR] [--] PROGRAM [ARGS...]
      Runs an unmodified, dynamically linked program and records its lock activity.
      DIR defaults to lock-whatif.lwtrace.

  lock-whatif report [DIR] [--cores N] [--metric total|workers] [--top N] [--html FILE]
      Ranks locks by predicted speedup of the whole program, next to their wait time.

  lock-whatif predict [DIR] CHANGE... [--cores N] [--metric total|workers]
      Predicts the effect of one or more changes made together:
        --shorten LOCK=50%    the work done under LOCK gets 50% cheaper
        --move-out LOCK=50%   50% of that work moves to after the unlock
        --split LOCK=8        LOCK becomes 8 locks, picked evenly
      LOCK is a number from `report` or any unique part of a lock's name.

  lock-whatif validate [--runs N] [--json FILE] [NAME...]
      Checks predictions against reality on this machine: records small programs, predicts a
      fix, then runs the version with the fix and compares.

Options for report and predict:
  --cores N     replay on N cores instead of the recorded number
  --metric      total: until the program ends (default). workers: from the first thread's
                start to the last worker's end; use it when the main thread sleeps for a fixed
                time.
  --pid PID     choose a process when the trace holds several
)";

int futex(std::atomic<std::uint32_t>* a, int op, std::uint32_t v) {
  return static_cast<int>(syscall(SYS_futex, a, op | FUTEX_PRIVATE_FLAG, v, nullptr, nullptr, 0));
}

// Measures what blocking and waking cost here, for traces with too little contention to tell.
void write_costs(const fs::path& dir) {
  std::atomic<std::uint32_t> word{0};
  std::uint64_t begin = mono_ns();
  for (int i = 0; i < 2000; ++i) futex(&word, FUTEX_WAIT, 1);  // value differs: returns at once
  const std::uint64_t retry = (mono_ns() - begin) / 2000;

  begin = mono_ns();
  for (int i = 0; i < 2000; ++i) futex(&word, FUTEX_WAKE, 1);
  const std::uint64_t empty_wake = (mono_ns() - begin) / 2000;

  constexpr int kRounds = 300;
  std::atomic<std::uint64_t> woken_at{0};
  std::atomic<std::uint32_t> ack{0};
  std::vector<std::uint64_t> latency, call;
  std::thread sleeper([&] {
    for (std::uint32_t r = 0; r < kRounds; ++r) {
      while (word.load() == r) futex(&word, FUTEX_WAIT, r);
      woken_at = mono_ns();
      ack = r + 1;
    }
  });
  for (std::uint32_t r = 0; r < kRounds; ++r) {
    std::uint64_t until = mono_ns() + 60'000;  // long enough for the sleeper to be asleep
    while (mono_ns() < until) {}
    const std::uint64_t a = mono_ns();
    word = r + 1;
    futex(&word, FUTEX_WAKE, 1);
    const std::uint64_t b = mono_ns();
    while (ack.load() != r + 1) std::this_thread::yield();
    call.push_back(b - a);
    latency.push_back(woken_at.load() > a ? woken_at.load() - a : 0);
  }
  sleeper.join();
  std::sort(latency.begin(), latency.end());
  std::sort(call.begin(), call.end());
  std::ofstream out(dir / "costs");
  out << "retry_ns " << retry << "\nempty_wake_ns " << empty_wake
      << "\nwake_call_ns " << call[call.size() / 2] << "\nlatency_ns";
  for (std::uint64_t v : latency) out << ' ' << v;
  out << '\n';
}

WakeCosts read_costs(const fs::path& dir) {
  std::ifstream in(dir / "costs");
  std::string key;
  WakeCosts c;
  if (!(in >> key >> c.retry_ns >> key >> c.empty_wake_ns >> key >> c.wake_call_ns >> key)) return {};
  for (std::uint64_t v; in >> v;) c.latency_ns.push_back(v);
  return c;
}

fs::path find_shim() {
  if (const char* s = std::getenv("LOCK_WHATIF_SHIM")) return s;
  const fs::path exe = fs::read_symlink("/proc/self/exe").parent_path();
  for (const fs::path& p : {exe / "liblockwhatif.so", exe / "../lib/lock-whatif/liblockwhatif.so"})
    if (fs::exists(p)) return fs::canonical(p);
  throw std::runtime_error("cannot find liblockwhatif.so next to the program or in ../lib/lock-whatif");
}

}  // namespace

int record(const fs::path& dir, const std::vector<std::string>& command, bool quiet) {
  if (fs::exists(dir)) {
    // Replace an earlier trace, but never somebody's unrelated directory.
    if (!fs::is_empty(dir) && !fs::exists(dir / "costs"))
      throw std::runtime_error(dir.string() + " exists and is not a lock-whatif trace");
    fs::remove_all(dir);
  }
  fs::create_directories(dir);
  write_costs(dir);
  const std::string shim = find_shim().string();
  std::string preload = shim;
  if (const char* old = std::getenv("LD_PRELOAD"); old != nullptr && *old != 0)
    preload += std::string(":") + old;
  const std::string out = fs::absolute(dir).string();
  const pid_t pid = fork();
  if (pid < 0) throw std::runtime_error("fork failed");
  if (pid == 0) {
    setenv("LD_PRELOAD", preload.c_str(), 1);
    setenv("LOCK_WHATIF_DIR", out.c_str(), 1);
    if (quiet) {
      const int null = open("/dev/null", O_WRONLY);
      dup2(null, 1);
      dup2(null, 2);
    }
    std::vector<char*> argv;
    for (const auto& a : command) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    std::fprintf(stderr, "lock-whatif: cannot run %s: %s\n", argv[0], std::strerror(errno));
    std::_Exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

Program load(const fs::path& dir, int pid) {
  const Trace trace = read_trace(dir, pid);
  Program p = build_program(trace, read_costs(dir));
  name_locks(trace, p);
  if (trace.other_processes > 0)
    std::fprintf(stderr, "note: %zu other process(es) were recorded too; showing pid %d (%s)\n",
                 trace.other_processes, trace.pid, p.exe.c_str());
  return p;
}

namespace {

template <typename T>
T number(const std::string& s, const char* what, T low, T high) {
  T v{};
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size() || v < low || v > high)
    throw std::invalid_argument(std::string("bad value for ") + what + ": '" + s + "'");
  return v;
}

struct PendingChange {
  Change::Kind kind;
  std::string lock, amount;
};

int main_checked(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
    std::cout << kUsage;
    return args.empty() ? 2 : 0;
  }
  if (args[0] == "--version") {
    std::cout << "lock-whatif " << LOCK_WHATIF_VERSION << '\n';
    return 0;
  }
  const std::string command = args[0];
  std::size_t i = 1;
  auto value = [&](const std::string& flag) {
    if (++i >= args.size()) throw std::invalid_argument(flag + " needs a value");
    return args[i];
  };

  if (command == "record") {
    fs::path dir = "lock-whatif.lwtrace";
    for (; i < args.size() && args[i].starts_with("-"); ++i) {
      if (args[i] == "--") {
        ++i;
        break;
      }
      if (args[i] != "-o") throw std::invalid_argument("unknown option " + args[i]);
      dir = value("-o");
    }
    if (i >= args.size()) throw std::invalid_argument("record needs a program to run");
    const int rc = record(dir, {args.begin() + static_cast<std::ptrdiff_t>(i), args.end()}, false);
    if (rc == 127) return rc;
    std::fprintf(stderr, "lock-whatif: program exited with %d; trace in %s\n", rc,
                 dir.string().c_str());
    std::fprintf(stderr, "Next: lock-whatif report %s\n", dir.string().c_str());
    return rc;
  }

  ReportOptions report;
  ValidateOptions validation;
  std::vector<std::string> positional;
  std::vector<PendingChange> pending;
  int pid = 0;
  for (; i < args.size(); ++i) {
    const std::string a = args[i];
    if (a == "--cores") {
      report.predict.cores = number(value(a), "--cores", 1, 4096);
    } else if (a == "--metric") {
      const std::string m = value(a);
      if (m != "total" && m != "workers") throw std::invalid_argument("--metric is total or workers");
      report.predict.metric = m == "total" ? Metric::kTotal : Metric::kWorkers;
    } else if (a == "--top") {
      report.top = number(value(a), "--top", 1, 1000);
    } else if (a == "--html") {
      report.html = value(a);
    } else if (a == "--pid") {
      pid = number(value(a), "--pid", 1, 1 << 30);
    } else if (a == "--runs") {
      validation.runs = number(value(a), "--runs", 1, 1000);
    } else if (a == "--json") {
      validation.json = value(a);
    } else if (a == "--shorten" || a == "--move-out" || a == "--split") {
      const std::string v = value(a);
      const auto eq = v.rfind('=');
      if (eq == std::string::npos || eq == 0)
        throw std::invalid_argument(a + " needs LOCK=AMOUNT, got '" + v + "'");
      pending.push_back({a == "--shorten"    ? Change::kShorten
                         : a == "--move-out" ? Change::kMoveOut
                                             : Change::kSplit,
                         v.substr(0, eq), v.substr(eq + 1)});
    } else if (a.starts_with("-")) {
      throw std::invalid_argument("unknown option " + a);
    } else {
      positional.push_back(a);
    }
  }

  if (command == "validate") {
    validation.names = positional;
    return validate(validation);
  }
  if (command != "report" && command != "predict")
    throw std::invalid_argument("unknown command " + command);
  if (positional.size() > 1) throw std::invalid_argument("unexpected argument " + positional[1]);
  const Program p = load(positional.empty() ? "lock-whatif.lwtrace" : positional[0], pid);
  if (command == "report") return print_report(p, report);

  if (pending.empty())
    throw std::invalid_argument("predict needs --shorten, --move-out or --split");
  std::vector<Change> changes;
  for (const PendingChange& c : pending) {
    Change change;
    change.kind = c.kind;
    change.group = find_group(p, c.lock);
    if (c.kind == Change::kSplit) {
      change.ways = number<std::uint32_t>(c.amount, "--split", 2, 65536);
    } else {
      std::string s = c.amount;
      if (s.empty() || s.back() != '%')
        throw std::invalid_argument("write the amount as a percentage, for example 50%");
      s.pop_back();
      change.amount = number(s, "the percentage", 1, 100) / 100.0;
    }
    changes.push_back(change);
  }
  return print_prediction(p, changes, report.predict);
}

}  // namespace
}  // namespace lockwhatif

int main(int argc, char** argv) {
  try {
    return lockwhatif::main_checked(argc, argv);
  } catch (const std::invalid_argument& e) {
    std::fprintf(stderr, "lock-whatif: %s\nRun lock-whatif --help for usage.\n", e.what());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "lock-whatif: %s\n", e.what());
    return 1;
  }
}
