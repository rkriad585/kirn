#pragma once

#include <string>

namespace kirn::ffi {

// Native FFI is trusted by default. KIRN_FFI_SANDBOX=1 disables in-process
// native loading; KIRN_LIBS optionally restricts native artifacts to roots.
bool sandboxEnabled();
bool checkNativeLoad(const std::string& path, std::string& error);

} // namespace kirn::ffi
