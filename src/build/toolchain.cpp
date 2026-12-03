#include "build/toolchain.h"

#include <cstdlib>
#include <cctype>
#include <iostream>
#include <string>

namespace kirn::build {

namespace {

std::string nullDevice() {
#ifdef _WIN32
    return "nul";
#else
    return "/dev/null";
#endif
}

std::string compilerEnvName(const char* triple) {
    std::string name = "KIRN_CXX_";
    for (const char* p = triple; *p; ++p)
        name += *p == '-' ? '_' : static_cast<char>(std::toupper(
            static_cast<unsigned char>(*p)));
    return name;
}

}  // namespace

std::string hostTarget() {
#if defined(_WIN32)
    const std::string os = "windows";
#elif defined(__APPLE__)
    const std::string os = "darwin";
#elif defined(__linux__)
    const std::string os = "linux";
#else
    const std::string os = "unknown";
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
    const std::string arch = "arm64";
#else
    const std::string arch = "amd64";
#endif
    return os + "-" + arch;
}

const std::vector<kirn::driver::TargetInfo>& targetMatrix() {
    using kirn::driver::TargetInfo;
    static const std::vector<TargetInfo> targets = {
        {"windows-amd64", ".exe", true,
         {"x86_64-w64-mingw32-g++", "x86_64-w64-mingw32-clang++"}},
        {"windows-arm64", ".exe", true,
         {"aarch64-w64-mingw32-g++", "aarch64-w64-mingw32-clang++"}},
        {"linux-amd64", "", false,
         {"x86_64-linux-gnu-g++", "x86_64-linux-gnu-c++",
          "x86_64-linux-musl-g++"}},
        {"linux-arm64", "", false,
         {"aarch64-linux-gnu-g++", "aarch64-linux-gnu-c++",
          "aarch64-linux-musl-g++"}},
        {"darwin-amd64", "", false,
         {"o64-clang++", "x86_64-apple-darwin-clang++"}},
        {"darwin-arm64", "", false,
         {"oa64-clang++", "aarch64-apple-darwin-clang++"}},
    };
    return targets;
}

const kirn::driver::TargetInfo* findTarget(const std::string& target) {
    for (const auto& candidate : targetMatrix())
        if (target == candidate.triple) return &candidate;
    return nullptr;
}

bool validTarget(const std::string& target) { return findTarget(target) != nullptr; }

bool toolchainWorks(const std::string& compiler) {
    const std::string command = "cd . && \"" + compiler + "\" --version >" +
                                nullDevice() + " 2>" + nullDevice();
    return std::system(command.c_str()) == 0;
}

std::string resolveCrossCxx(const kirn::driver::TargetInfo* target) {
    if (!target) return {};
    const std::string envName = compilerEnvName(target->triple);
    if (const char* configured = std::getenv(envName.c_str())) {
        if (toolchainWorks(configured)) return configured;
        std::cerr << "kirn build: warning[W9007]: $" << envName << "="
                  << configured << " is not runnable, probing PATH\n";
    }
    if (const char* generic = std::getenv("KIRN_CXX"))
        if (toolchainWorks(generic)) return generic;
    for (const auto& candidate : target->cxxCandidates)
        if (toolchainWorks(candidate)) return candidate;
    return {};
}

}  // namespace kirn::build
