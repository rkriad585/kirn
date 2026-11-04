#pragma once

#include "mir/mir.h"

namespace kirn::mir {

// Fold side-effect-free scalar Unary/Binary instructions in place. Value IDs,
// CFG edges, and instruction spans remain stable so verification and diagnostics
// continue to refer to the original MIR locations.
size_t optimizeConstants(Program& p);

}  // namespace kirn::mir
