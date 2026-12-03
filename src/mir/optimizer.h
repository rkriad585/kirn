#pragma once

#include "mir/mir.h"

namespace kirn::mir {

// Fold side-effect-free scalar Unary/Binary instructions in place. Value IDs,
// CFG edges, and instruction spans remain stable so verification and diagnostics
// continue to refer to the original MIR locations.
size_t optimizeConstants(Program& p);

// Mark closed, non-escaping struct allocations as stack-lowering candidates.
// This is intentionally conservative: only direct field reads/writes are
// accepted; calls, returns, captures, aggregates, and memory stores keep the
// allocation heap-backed.
size_t markNonEscapingAllocations(Program& p);

}  // namespace kirn::mir
