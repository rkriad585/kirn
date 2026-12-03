// Shared target and compiler policy for the Kirn build backends.
#ifndef KIRN_BUILD_TOOLCHAIN_H
#define KIRN_BUILD_TOOLCHAIN_H

#include "driver/driver.h"

namespace kirn::build {

std::string hostTarget();
const std::vector<kirn::driver::TargetInfo>& targetMatrix();
const kirn::driver::TargetInfo* findTarget(const std::string& target);
bool validTarget(const std::string& target);
bool toolchainWorks(const std::string& compiler);
std::string resolveCrossCxx(const kirn::driver::TargetInfo* target);

}  // namespace kirn::build

#endif
