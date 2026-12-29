// Runs real programs with and without the shim. Usage: shim_test BIN_DIR
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <map>

#include "../src/analyzer/symbols.h"
#include "../src/analyzer/trace.h"
#include "../src/analyzer/whatif.h"
#include "check.h"

using namespace lockwhatif;
namespace fs = std::filesystem;

namespace {

fs::path bin;

struct Output {
  int status = 0;
  std::string text;
};
Output shell(const std::string& command) {
  Output o;
  FILE* f = popen((command + " 2>&1").c_str(), "r");
  if (f == nullptr) throw std::runtime_error("popen failed");
  std::array<char, 512> buf;
  while (std::size_t n = fread(buf.data(), 1, buf.size(), f)) o.text.append(buf.data(), n);
  const int rc = pclose(f);
  o.status = WIFEXITED(rc) ? WEXITSTATUS(rc) : 128 + WTERMSIG(rc);
  return o;
}

struct Recording {
  Trace trace;
  Program program;
  std::map<int, std::uint64_t> count;  // events per type
  std::uint64_t operator[](EventType t) const {
    auto it = count.find(static_cast<int>(t));
    return it == count.end() ? 0 : it->second;
  }
};

// Records a mode, checks that the program behaves as it does alone, and reads the trace.
Recording record(const std::string& mode, const std::string& env = "") {
  const fs::path dir = fs::temp_directory_path() / ("lwi-shim-test." + std::to_string(getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const std::string victim = (bin / "lwi-victim").string() + " " + mode;
  const Output plain = shell(victim);
  const Output traced = shell(env + " LOCK_WHATIF_DIR=" + dir.string() + " LD_PRELOAD=" +
                              (bin / "liblockwhatif.so").string() + " " + victim);
  CHECK(plain.status == traced.status);
  CHECK(plain.text == traced.text);
  if (plain.text != traced.text) std::printf("  alone: %s  traced: %s", plain.text.c_str(), traced.text.c_str());
  Recording r;
  r.trace = read_trace(dir);
  CHECK(r.trace.other_processes == 0);
  r.program = build_program(r.trace);
  name_locks(r.trace, r.program);
  for (const auto& t : r.trace.threads)
    for (const Event& e : t.events) ++r.count[static_cast<int>(e.type())];
  fs::remove_all(dir);
  return r;
}

std::uint64_t acquisitions(const Recording& r, const std::string& lock) {
  std::uint64_t n = 0;
  for (const LockInfo& l : r.program.locks)
    if (l.name == lock) n += l.acquisitions;
  return n;
}

}  // namespace

TEST(every_acquisition_is_recorded_across_buffer_flushes) {
  const Recording r = record("counting");
  CHECK(acquisitions(r, "counter_lock") == 800'000);
  CHECK(r[EventType::kFlushBegin] > 0);
  CHECK(r.program.dropped == 0);
  CHECK(r.program.threads.size() == 5);
  CHECK(simulate(r.program, {}).finished);
}

TEST(condition_variables_work_and_waits_find_their_signal) {
  const Recording r = record("pipeline");
  CHECK(r[EventType::kCondSignal] == 20'000 && r[EventType::kCondBroadcast] == 3);
  CHECK(r[EventType::kCondWaitBegin] == r[EventType::kCondWaitEnd]);
  // Spurious wake-ups are allowed, but they are rare.
  CHECK(r.program.unmatched_waits * 100 <= r[EventType::kCondWaitEnd]);
  CHECK(simulate(r.program, {}).finished);
}

TEST(timeouts_are_kept) { 
  const Recording r = record("timeouts");
  CHECK(simulate(r.program, {}).total_ns > 25'000'000);
}

TEST(forked_child_does_not_touch_the_trace) {
  const Recording r = record("forking");
  CHECK(acquisitions(r, "counter_lock") == 4000);
}

TEST(holding_more_locks_than_the_buffer_loses_nothing) {
  const Recording r = record("nesting");
  CHECK(r[EventType::kLock] >= 100'000 && r[EventType::kUnlock] >= 100'000);
  CHECK(r.program.dropped == 0);
}

TEST(error_codes_pass_through) { record("errors"); }

TEST(reader_writer_locks_are_recorded) {
  const Recording r = record("readers");
  CHECK(r[EventType::kReadLock] + r[EventType::kReadLockEnd] == 15'000);
  CHECK(simulate(r.program, {}).finished);
}

TEST(exit_with_running_threads_keeps_the_trace) {
  const Recording r = record("abandoned");
  CHECK(r.program.threads.size() == 4);
  CHECK(acquisitions(r, "counter_lock") > 0);
}

TEST(short_lived_threads_are_joined) {
  const Recording r = record("many-threads");
  CHECK(r.program.threads.size() == 501);
  CHECK(r[EventType::kJoinEnd] == 500);
  CHECK(simulate(r.program, {}).finished);
}

TEST(size_limit_reports_dropped_events) {
  const Recording r = record("counting", "LOCK_WHATIF_MAX_MB=2");
  CHECK(r.program.dropped > 1'000'000);
}

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  bin = fs::absolute(argv[1]);
  return testing::run_all();
}
