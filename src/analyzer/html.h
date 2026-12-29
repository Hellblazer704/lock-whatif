#pragma once

#include <filesystem>

#include "program.h"

namespace lockwhatif {

// A self-contained page showing the replay per thread: running, holding, waiting.
void write_html(const Program& program, const std::filesystem::path& file, int cores);

}  // namespace lockwhatif
