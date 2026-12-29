#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "../analyzer/whatif.h"

namespace lockwhatif {

struct ReportOptions {
  PredictOptions predict;
  int top = 8;
  std::filesystem::path html;
};

struct ValidateOptions {
  int runs = 7;
  std::filesystem::path json;
  std::vector<std::string> names;
};

// Runs `command` with the shim loaded and returns its exit status.
int record(const std::filesystem::path& dir, const std::vector<std::string>& command, bool quiet);
Program load(const std::filesystem::path& dir, int pid);

// `text` is a 1-based rank from the report or part of a lock's name. Throws invalid_argument.
std::uint32_t find_group(const Program& program, const std::string& text);

int print_report(const Program& program, const ReportOptions& options);
int print_prediction(const Program& program, const std::vector<Change>& changes,
                     const PredictOptions& options);
int validate(const ValidateOptions& options);

}  // namespace lockwhatif
