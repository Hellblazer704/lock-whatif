#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "../common/trace_format.h"
#include "program.h"

namespace lockwhatif {

struct ThreadTrace {
  int tid = 0;
  std::vector<Event> events;  // timestamps already converted to ns since the trace began
};

struct Trace {
  int pid = 0;
  std::filesystem::path dir;
  std::map<std::string, std::string> meta;
  std::vector<ThreadTrace> threads;
  std::uint64_t hook_cost_ns = 0;
  std::map<std::uint64_t, std::vector<std::uint64_t>> stacks;  // return address -> frames
  std::size_t other_processes = 0;  // traced processes in the directory that were not chosen
};

// Reads the process with the most events, or `pid` if it is not 0. Throws std::runtime_error.
Trace read_trace(const std::filesystem::path& dir, int pid = 0);

// `calibrated` holds the wake-up costs measured when the trace was recorded.
Program build_program(const Trace& trace, const WakeCosts& calibrated = {});

}  // namespace lockwhatif
