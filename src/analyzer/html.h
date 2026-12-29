#pragma once

#include <filesystem>

#include "program.h"

namespace lockwhatif {

// A self-contained page that compares two replays thread by thread: the program as recorded,
// and with half the work under `group` moved out of the lock.
void write_html(const Program& program, std::uint32_t group, const std::filesystem::path& file,
                int cores);

}  // namespace lockwhatif
