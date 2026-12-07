#include "ffi/discover.h"

#include <regex>

namespace kirn::ffi {
namespace {

Kind cKind(std::string text) {
    const bool pointer = text.find('*') != std::string::npos;
    if (pointer && text.find("void") != std::string::npos) return Kind::Handle;
    if (pointer && (text.find("uint8_t") != std::string::npos ||
                    text.find("int8_t") != std::string::npos ||
                    text.find("unsigned char") != std::string::npos))
        return Kind::Bytes;
    if (!pointer && text.find("void") != std::string::npos) return Kind::Void;
    if (text.find("float") != std::string::npos ||
        text.find("double") != std::string::npos) return Kind::Float;
    if (text.find("char") != std::string::npos && text.find('*') != std::string::npos)
        return Kind::CString;
    if (text.find('*') != std::string::npos)
        return Kind::IntArray;
    return Kind::Int;
}

void addArgs(DiscoveredSymbol& symbol, const std::string& text,
             Kind (*kind)(std::string) = cKind) {
    if (text.empty() || text == "void") {
        symbol.argsKnown = true;
        return;
    }
    size_t start = 0;
    while (start <= text.size()) {
        size_t comma = text.find(',', start);
        std::string arg = text.substr(start, comma == std::string::npos
                                              ? std::string::npos : comma - start);
        symbol.signature.args.push_back(kind(arg));
        // Typedef-based callback parameters cannot be recovered reliably from
        // a C source regex. Keep arity discovery, but defer type validation to
        // the explicit Kirn sidecar rather than guessing that a typedef is an
        // integer or string pointer.
        if (arg.find("fn") != std::string::npos ||
            (arg.find('*') == std::string::npos &&
             arg.find("int") == std::string::npos &&
             arg.find("long") == std::string::npos &&
             arg.find("float") == std::string::npos &&
             arg.find("double") == std::string::npos &&
             arg.find("char") == std::string::npos &&
             arg.find("bool") == std::string::npos))
            symbol.argTypesKnown = false;
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    symbol.argsKnown = true;
}

} // namespace

std::vector<DiscoveredSymbol> discoverSymbols(const std::string& language,
                                              const std::string& source) {
    std::vector<DiscoveredSymbol> out;
    if (language == "rust") {
        const std::regex pattern(
            R"(\#\s*\[\s*no_mangle\s*\][\s\S]*?pub\s+extern\s+"C"\s+fn\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*(?:->\s*([^\s\{]+))?)");
        for (auto it = std::sregex_iterator(source.begin(), source.end(), pattern);
             it != std::sregex_iterator(); ++it) {
            DiscoveredSymbol symbol;
            symbol.name = (*it)[1].str();
            addArgs(symbol, (*it)[2].str());
            symbol.argTypesKnown = true;
            symbol.signature.ret = (*it)[3].str() == "()" ? Kind::Void : Kind::Int;
            symbol.returnKnown = !(*it)[3].str().empty();
            out.push_back(std::move(symbol));
        }
        return out;
    }
    if (language == "go") {
        const std::regex pattern(
            R"(//\s*export\s+([A-Za-z_][A-Za-z0-9_]*)[\s\S]*?func\s+\1\s*\(([^)]*)\)\s*([^\s\{]+)?)");
        for (auto it = std::sregex_iterator(source.begin(), source.end(), pattern);
             it != std::sregex_iterator(); ++it) {
            DiscoveredSymbol symbol;
            symbol.name = (*it)[1].str();
            addArgs(symbol, (*it)[2].str());
            symbol.argTypesKnown = true;
            symbol.signature.ret = (*it)[3].str().empty() ? Kind::Void : Kind::Int;
            symbol.returnKnown = !(*it)[3].str().empty();
            out.push_back(std::move(symbol));
        }
        return out;
    }
    if (language == "python" || language == "ruby") {
        const std::regex pattern = language == "python"
            ? std::regex(R"(\bdef\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\))")
            : std::regex(R"(^\s*def\s+([A-Za-z_][A-Za-z0-9_!?=]*)\s*(?:\(([^)]*)\))?)",
                         std::regex::multiline);
        for (auto it = std::sregex_iterator(source.begin(), source.end(), pattern);
             it != std::sregex_iterator(); ++it) {
            DiscoveredSymbol symbol;
            symbol.name = (*it)[1].str();
            addArgs(symbol, (*it)[2].str());
            symbol.signature.ret = Kind::Int;
            symbol.returnKnown = false;
            out.push_back(std::move(symbol));
        }
        return out;
    }

    // C/C++ v1 intentionally exposes only externally visible, C-like function
    // definitions. C++ callers must mark functions extern "C" in source so
    // discovery agrees with the dynamic-loader ABI.
    const std::regex pattern(
        R"(^[ \t]*(extern[ \t]+"C"[ \t]*)?(static[ \t]+)?(int64_t|uint64_t|int32_t|uint32_t|long|int|float|double|void[ \t]*\*|void|const[ \t]+char[ \t]*\*)[ \t]+([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(([^)]*)\)[ \t]*\{)",
        std::regex::multiline);
    for (auto it = std::sregex_iterator(source.begin(), source.end(), pattern);
         it != std::sregex_iterator(); ++it) {
        if ((*it)[2].matched) continue;
        DiscoveredSymbol symbol;
        symbol.name = (*it)[4].str();
        symbol.signature.ret = cKind((*it)[3].str());
        symbol.returnKnown = true;
        symbol.argTypesKnown = true;
        addArgs(symbol, (*it)[5].str());
        out.push_back(std::move(symbol));
    }
    return out;
}

} // namespace kirn::ffi
