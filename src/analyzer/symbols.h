#pragma once

#include "program.h"
#include "trace.h"

namespace lockwhatif {

// Names every lock after its global variable or, failing that, after the function that locks it
// most often, and puts locks with the same name in one group.
void name_locks(const Trace& trace, Program& program);

}  // namespace lockwhatif
