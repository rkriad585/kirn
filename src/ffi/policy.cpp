#include "ffi/policy.h"

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <vector>

namespace kirn::ffi {
namespace fs = std::filesystem;

namespace {
bool truthy(const char* value) {
    if (!value) return false;
    std::string text(value);
    for (char& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text == "1" || text == "true" || text == "yes" || text == "on";
}

std::vector<fs::path> roots() {
    const char* value = std::getenv("KIRN_LIBS");
    if (!value || !*value) return {};
    std::string text(value);
#ifdef _WIN32
    const char separator = ';';
#else
    const char separator = ':';
#endif
    std::stringstream input(text);
    std::string item;
    std::vector<fs::path> out;
    while (std::getline(input, item, separator))
        if (!item.empty()) out.push_back(fs::weakly_canonical(fs::path(item)));
    return out;
}
} // namespace

bool sandboxEnabled() {
    return truthy(std::getenv("KIRN_FFI_SANDBOX"));
}

bool checkNativeLoad(const std::string& path, std::string& error) {
    if (sandboxEnabled()) {
        error = "native FFI is disabled by --ffi-sandbox; use an explicit subprocess adapter";
        return false;
    }
    const auto allowed = roots();
    if (allowed.empty()) return true;
    std::error_code ec;
    const fs::path candidate = fs::weakly_canonical(fs::path(path), ec);
    if (ec) {
        error = "cannot canonicalize native FFI artifact '" + path + "'";
        return false;
    }
    for (const auto& root : allowed) {
        auto relative = candidate.lexically_relative(root);
        if (!relative.empty() && relative.native().rfind("..", 0) != 0)
            return true;
    }
    error = "native FFI artifact is outside KIRN_LIBS allow-list: '" + path + "'";
    return false;
}

} // namespace kirn::ffi
