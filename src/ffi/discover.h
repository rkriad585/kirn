#pragma once

#include <string>
#include <vector>

#include "ffi/ffi.h"

namespace kirn::ffi {

// A conservative source-level inventory. Explicit extern declarations remain
// authoritative; these records are used to validate arity/types and to expose
// discovered functions when a language has a stable export marker.
struct DiscoveredSymbol {
    std::string name;
    Signature signature;
    bool function = true;
    bool argsKnown = false;
    bool argTypesKnown = false;
    bool returnKnown = false;
};

std::vector<DiscoveredSymbol> discoverSymbols(const std::string& language,
                                              const std::string& source);

} // namespace kirn::ffi
