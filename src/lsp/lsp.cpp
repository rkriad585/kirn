#include "lsp/lsp.h"
#include "ast/ast.h"
#include "driver/driver.h"
#include "support/diag.h"
#include "sema/checker.h"
#include "util/tomlmini.h"
#include "lex/lexer.h"
#include "parser/parser.h"

#include <cctype>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <tuple>
#include <variant>
#include <vector>
#include <map>
#include <set>
#include <filesystem>
#include <functional>
#include <regex>
#include <cstdlib>

namespace kirn::lsp {
namespace {

struct Json {
    using Object = std::vector<std::pair<std::string, Json>>;
    using Array = std::vector<Json>;
    std::variant<std::nullptr_t, bool, double, std::string, Object, Array> value;

    const Json* get(const std::string& key) const {
        if (const auto* obj = std::get_if<Object>(&value))
            for (const auto& [k, v] : *obj) if (k == key) return &v;
        return nullptr;
    }
    std::string dump() const {
        if (std::holds_alternative<std::nullptr_t>(value)) return "null";
        if (const auto* b = std::get_if<bool>(&value)) return *b ? "true" : "false";
        if (const auto* n = std::get_if<double>(&value)) {
            std::ostringstream s; s << std::setprecision(17) << *n; return s.str();
        }
        if (const auto* str = std::get_if<std::string>(&value)) {
            std::string out = "\"";
            for (unsigned char c : *str) {
                if (c == '"') out += "\\\"";
                else if (c == '\\') out += "\\\\";
                else if (c == '\n') out += "\\n";
                else if (c == '\r') out += "\\r";
                else if (c == '\t') out += "\\t";
                else if (c < 0x20) { char b[7]; snprintf(b, sizeof b, "\\u%04x", c); out += b; }
                else out.push_back(static_cast<char>(c));
            }
            return out + "\"";
        }
        if (const auto* obj = std::get_if<Object>(&value)) {
            std::string out = "{";
            for (size_t i = 0; i < obj->size(); ++i) {
                if (i) out += ",";
                out += Json{(*obj)[i].first}.dump() + ":" + (*obj)[i].second.dump();
            }
            return out + "}";
        }
        const auto& arr = std::get<Array>(value);
        std::string out = "[";
        for (size_t i = 0; i < arr.size(); ++i) { if (i) out += ","; out += arr[i].dump(); }
        return out + "]";
    }
};

struct IndexedSymbol {
    std::string name;
    std::string uri;
    int line = 0;
    int character = 0;
};

struct ImportBinding {
    std::string module;
    std::string exported;
    std::string local;
    bool direct = false;
};

using ModuleIndex = std::map<std::string, std::vector<IndexedSymbol>>;

class Parser {
    const std::string& s; size_t p = 0;
    void ws() { while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p; }
    bool take(char c) { ws(); if (p < s.size() && s[p] == c) { ++p; return true; } return false; }
    bool literal(const char* text) { ws(); size_t n = std::strlen(text); if (s.compare(p, n, text) != 0) return false; p += n; return true; }
    Json parseString() {
        Json out{std::string{}}; if (!take('"')) throw 1;
        auto& v = std::get<std::string>(out.value);
        while (p < s.size() && s[p] != '"') {
            char c = s[p++];
            if (c == '\\' && p < s.size()) {
                char e = s[p++];
                if (e == 'n') v += '\n';
                else if (e == 'r') v += '\r';
                else if (e == 't') v += '\t';
                else if (e == 'b') v += '\b';
                else if (e == 'f') v += '\f';
                else if (e == 'u' && p + 4 <= s.size()) {
                    unsigned value = 0;
                    for (int i = 0; i < 4; ++i) {
                        char digit = s[p++];
                        value = value * 16 + (digit >= '0' && digit <= '9' ? digit - '0' :
                                              digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 :
                                              digit - 'A' + 10);
                    }
                    if (value < 0x80) v.push_back(static_cast<char>(value));
                    else if (value < 0x800) {
                        v.push_back(static_cast<char>(0xc0 | (value >> 6)));
                        v.push_back(static_cast<char>(0x80 | (value & 0x3f)));
                    } else {
                        v.push_back(static_cast<char>(0xe0 | (value >> 12)));
                        v.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3f)));
                        v.push_back(static_cast<char>(0x80 | (value & 0x3f)));
                    }
                } else v += e;
            }
            else v += c;
        }
        if (!take('"')) throw 1;
        return out;
    }
    Json parseValue() {
        ws();
        if (p < s.size() && s[p] == '"') return parseString();
        if (take('{')) { Json::Object o; ws(); if (!take('}')) { do { Json k = parseString(); if (!take(':')) throw 1; o.emplace_back(std::get<std::string>(k.value), parseValue()); } while (take(',')); if (!take('}')) throw 1; } return Json{o}; }
        if (take('[')) { Json::Array a; ws(); if (!take(']')) { do a.push_back(parseValue()); while (take(',')); if (!take(']')) throw 1; } return Json{a}; }
        if (literal("true")) return Json{true};
        if (literal("false")) return Json{false};
        if (literal("null")) return Json{nullptr};
        ws(); size_t begin = p; while (p < s.size() && std::strchr("-+.0123456789eE", s[p])) ++p; if (begin == p) throw 1; return Json{std::stod(s.substr(begin, p - begin))};
    }
public: explicit Parser(const std::string& input) : s(input) {} Json parse() { Json v = parseValue(); ws(); if (p != s.size()) throw 1; return v; }
};

bool readFrame(std::istream& in, std::string& body) {
    std::string line; long length = -1;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        if (line.rfind("Content-Length:", 0) == 0) length = std::stol(line.substr(15));
    }
    if (length < 0) return false;
    body.assign(static_cast<size_t>(length), '\0');
    in.read(body.data(), length);
    return in.gcount() == length;
}

void writeFrame(std::ostream& out, const std::string& body) {
    out << "Content-Length: " << body.size() << "\r\n\r\n" << body << std::flush;
}

std::string stringValue(const Json* value) {
    return value && std::holds_alternative<std::string>(value->value)
        ? std::get<std::string>(value->value) : std::string{};
}

std::string uriToPath(const std::string& uri) {
    std::string path = uri.rfind("file://", 0) == 0 ? uri.substr(7) : uri;
    std::string decoded;
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '%' && i + 2 < path.size()) {
            char hex[3] = {path[i + 1], path[i + 2], 0};
            char* end = nullptr;
            long value = std::strtol(hex, &end, 16);
            if (end && *end == 0) { decoded.push_back(static_cast<char>(value)); i += 2; continue; }
        }
        decoded.push_back(path[i]);
    }
#ifdef _WIN32
    if (decoded.size() > 2 && decoded[0] == '/' && std::isalpha(static_cast<unsigned char>(decoded[1])) && decoded[2] == ':') decoded.erase(decoded.begin());
#endif
    return decoded;
}

size_t positionOffset(const std::string& source, int line, int character) {
    size_t offset = 0;
    for (int current = 0; current < line && offset < source.size(); ++current) {
        size_t newline = source.find('\n', offset);
        if (newline == std::string::npos) return source.size();
        offset = newline + 1;
    }
    return std::min(offset + static_cast<size_t>(std::max(character, 0)), source.size());
}

int numberValue(const Json* value, int fallback = 0) {
    return value && std::holds_alternative<double>(value->value)
        ? static_cast<int>(std::get<double>(value->value)) : fallback;
}

void applyContentChanges(std::string& source, const Json& changes) {
    if (!std::holds_alternative<Json::Array>(changes.value)) return;
    for (const auto& change : std::get<Json::Array>(changes.value)) {
        std::string text = stringValue(change.get("text"));
        const Json* range = change.get("range");
        if (!range) { source = std::move(text); continue; }
        const Json* start = range->get("start"); const Json* end = range->get("end");
        if (!start || !end) continue;
        size_t begin = positionOffset(source, numberValue(start->get("line")), numberValue(start->get("character")));
        size_t finish = positionOffset(source, numberValue(end->get("line")), numberValue(end->get("character")));
        if (finish < begin) std::swap(begin, finish);
        source.replace(begin, finish - begin, text);
    }
}

kirn::sema::LintConfig readLintConfig(const std::string& root) {
    kirn::sema::LintConfig cfg;
    if (root.empty()) return cfg;
    std::ifstream file(std::filesystem::path(root) / "kirn.toml");
    if (!file) return cfg;
    std::stringstream text;
    text << file.rdbuf();
    auto doc = kirn::tomlmini::parse(text.str());
    auto readCodes = [&](const std::string& key, std::set<std::string>& dst) {
        auto it = doc.kv.find("lint." + key);
        if (it == doc.kv.end()) return;
        const std::string& raw = it->second;
        for (size_t p = 0; p < raw.size();) {
            size_t q = raw.find('"', p);
            if (q == std::string::npos) break;
            size_t e = raw.find('"', q + 1);
            if (e == std::string::npos) break;
            dst.insert(raw.substr(q + 1, e - q - 1));
            p = e + 1;
        }
    };
    readCodes("allow", cfg.allow);
    readCodes("deny", cfg.deny);
    return cfg;
}

kirn::sema::Checker::ExternalModules externalModuleInterfaces(
    const std::string& uri, const std::string& source, const std::string& root,
    const std::map<std::string, std::string>& documents) {
    kirn::sema::Checker::ExternalModules result;
    kirn::sema::Checker::ExternalModules byModule;
    auto canonicalModule = [](std::string module) {
        if (module.size() > 3 &&
            module.compare(module.size() - 3, 3, ".kn") == 0)
            module.erase(module.size() - 3);
        return module;
    };
    auto moduleBasename = [&](const std::string& module) {
        auto canonical = canonicalModule(module);
        auto dot = canonical.rfind('.');
        return dot == std::string::npos ? canonical : canonical.substr(dot + 1);
    };
    std::vector<std::string> imports;
    kirn::driver::collectImports(uri, source, imports);
    auto dirs = kirn::driver::libDirsFor(root.empty() ? uri : root);
    for (const auto& imported : imports) {
        std::string path, text;
        if (!kirn::driver::resolveSource(imported, dirs, path, text)) continue;
        std::string importedUri = "file://" + path;
        auto open = documents.find(importedUri);
        if (open != documents.end()) text = open->second;
        kirn::DiagEngine importedDiags;
        std::unique_ptr<kirn::sema::Checker> importedChecker;
        auto body = kirn::driver::frontEnd(importedUri, text, importedDiags,
                                           importedChecker);
        if (!importedChecker) continue;
        auto& functions = byModule[canonicalModule(imported)];
        for (const auto& stmt : body) {
            if (!stmt || !stmt->pub || stmt->kind != kirn::ast::StKind::FuncDef ||
                stmt->name.empty()) continue;
            if (const auto* sig = importedChecker->funcSig(*stmt))
                functions[stmt->name] = *sig;
        }
    }
    // Bind each import to the name the checker actually sees. Keeping the
    // source module path in `byModule` avoids merging `one.alpha` and
    // `two.alpha`; aliases then select the correct interface independently.
    kirn::DiagEngine parseDiags;
    auto tokens = kirn::Lexer(source, uri, parseDiags).lexAll();
    auto current = kirn::Parser(tokens, parseDiags).parseProgram();
    for (const auto& stmt : current) {
        if (!stmt || stmt->fromImport || stmt->moduleName.empty()) continue;
        auto full = canonicalModule(stmt->moduleName);
        auto moduleIt = byModule.find(full);
        if (moduleIt == byModule.end()) continue;
        std::string local = stmt->importAlias.empty()
                                ? moduleBasename(stmt->moduleName)
                                : stmt->importAlias;
        result[local] = moduleIt->second;
    }
    // `from module import name [as alias]` binds the function directly in the
    // caller scope. Parse the import declarations once and expose those names
    // through the reserved direct-import bucket instead of making every
    // unqualified call dynamic.
    auto direct = result[""];
    for (const auto& stmt : current) {
        if (!stmt || !stmt->fromImport) continue;
        auto moduleIt = byModule.find(canonicalModule(stmt->moduleName));
        if (moduleIt == byModule.end()) continue;
        for (const auto& item : stmt->importItems) {
            auto fn = moduleIt->second.find(item.name);
            if (fn != moduleIt->second.end())
                direct[item.alias.empty() ? item.name : item.alias] = fn->second;
        }
    }
    result[""] = std::move(direct);
    return result;
}

void publishDiagnostics(std::ostream& out, const std::string& uri,
                        const std::string& source,
                        const kirn::sema::LintConfig& lint,
                        const kirn::sema::Checker::ExternalModules& external = {}) {
    kirn::DiagEngine diags;
    kirn::driver::frontEnd(uri, source, diags, lint,
                           [&](kirn::sema::Checker& checker) {
                               checker.setExternalModules(external);
                           });
    std::string items = "[";
    for (size_t i = 0; i < diags.diags().size(); ++i) {
        const auto& d = diags.diags()[i];
        if (i) items += ",";
        const auto span = d.span.valid() ? d.span : kirn::SpanRange::point(d.line, d.col);
        int severity = d.sev == kirn::Sev::Warning ? 2 :
                       d.sev == kirn::Sev::Note ? 3 : 1;
        items += "{\"range\":{\"start\":{\"line\":" +
                 std::to_string(span.line ? span.line - 1 : 0) +
                 ",\"character\":" + std::to_string(span.col ? span.col - 1 : 0) +
                 "},\"end\":{\"line\":" +
                 std::to_string(span.endLine ? span.endLine - 1 : 0) +
                 ",\"character\":" + std::to_string(span.endCol ? span.endCol - 1 : 0) +
                 "}},\"severity\":" + std::to_string(severity) +
                 ",\"code\":" + Json{d.code}.dump() +
                 ",\"source\":\"kirnc\",\"message\":" + Json{d.message}.dump();
        if (d.code == "W0110") items += ",\"tags\":[2]";
        if (!d.notes.empty()) {
            items += ",\"relatedInformation\":[";
            for (size_t n = 0; n < d.notes.size(); ++n) {
                if (n) items += ",";
                const auto& note = d.notes[n];
                items += "{\"location\":{\"uri\":" + Json{uri}.dump() +
                         ",\"range\":{\"start\":{\"line\":" +
                         std::to_string(note.span.line ? note.span.line - 1 : 0) +
                         ",\"character\":" + std::to_string(note.span.col ? note.span.col - 1 : 0) +
                         "},\"end\":{\"line\":" +
                         std::to_string(note.span.endLine ? note.span.endLine - 1 : 0) +
                         ",\"character\":" + std::to_string(note.span.endCol ? note.span.endCol - 1 : 0) +
                         "}}},\"message\":" + Json{note.message}.dump() + "}";
            }
            items += "]";
        }
        items += "}";
    }
    items += "]";
    writeFrame(out, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":" +
               Json{uri}.dump() + ",\"diagnostics\":" + items + "}}");
}

std::string wordAt(const std::string& source, int line, int character) {
    size_t start = 0;
    for (int i = 0; i < line && start < source.size(); ++i) {
        size_t nl = source.find('\n', start);
        if (nl == std::string::npos) return {};
        start = nl + 1;
    }
    size_t pos = std::min(start + static_cast<size_t>(std::max(character, 0)), source.size());
    size_t left = pos, right = pos;
    while (left > start && (std::isalnum(static_cast<unsigned char>(source[left - 1])) || source[left - 1] == '_')) --left;
    while (right < source.size() && (std::isalnum(static_cast<unsigned char>(source[right])) || source[right] == '_')) ++right;
    return source.substr(left, right - left);
}

std::string hoverResult(const std::string& source, int line, int character) {
    const std::string word = wordAt(source, line, character);
    if (word.empty()) return "null";
    std::smatch match;
    std::regex fn("\\bfn\\s+" + word + "\\s*\\(([^)]*)\\)\\s*(?:->\\s*([A-Za-z0-9_\\[\\]]+))?");
    if (std::regex_search(source, match, fn)) {
        std::string signature = "fn " + word + "(" + match[1].str() + ")";
        if (match.size() > 2 && match[2].matched) signature += " -> " + match[2].str();
        return "{\"contents\":{\"kind\":\"markdown\",\"value\":\"```kirn\\n" +
               Json{signature}.dump().substr(1, Json{signature}.dump().size() - 2) +
               "\\n```\"}}";
    }
    std::regex binding("\\b(?:var|const)\\s+" + word + "\\s*(?::\\s*([A-Za-z0-9_\\[\\]]+))?");
    if (std::regex_search(source, match, binding)) {
        std::string type = match.size() > 1 && match[1].matched ? match[1].str() : "inferred";
        std::string value = word + " : " + type;
        return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + Json{value}.dump() + "}}";
    }
    static const std::set<std::string> builtins = {"Int","Float","Bool","Str","String","Char","none","true","false","print","len","range"};
    if (builtins.count(word)) return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + Json{word + " (Kirn builtin)"}.dump() + "}}";
    return "null";
}

std::string checkerHoverResult(const std::string& uri, const std::string& source,
                               int line, int character) {
    kirn::DiagEngine diags;
    std::unique_ptr<kirn::sema::Checker> checker;
    auto body = kirn::driver::frontEnd(uri, source, diags, checker);
    if (!checker) return hoverResult(source, line, character);
    const std::string word = wordAt(source, line, character);
    for (const auto& stmt : body) {
        if (stmt->name != word) continue;
        if (stmt->kind == kirn::ast::StKind::FuncDef || stmt->kind == kirn::ast::StKind::TraitDef) {
            const kirn::sema::FuncSig* sig = checker->funcSig(*stmt);
            if (!sig) break;
            std::string label = "fn " + word + "(";
            for (size_t i = 0; i < sig->params.size(); ++i) {
                if (i) label += ", ";
                if (i < sig->names.size() && !sig->names[i].empty()) label += sig->names[i] + ": ";
                label += sig->params[i] ? kirn::sema::toString(*sig->params[i]) : "unknown";
            }
            label += ") -> " + (sig->ret ? kirn::sema::toString(*sig->ret) : "none");
            return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + Json{label}.dump() + "}}";
        }
        if ((stmt->kind == kirn::ast::StKind::VarDecl || stmt->kind == kirn::ast::StKind::ConstDecl) && stmt->target) {
            kirn::sema::TyP type;
            if (stmt->declType) type = checker->resolveType(stmt->declType);
            else if (stmt->value) type = checker->typeOf(*stmt->value);
            if (type) return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + Json{word + " : " + kirn::sema::toString(*type)}.dump() + "}}";
        }
    }
    return hoverResult(source, line, character);
}

std::vector<kirn::Token> syntaxTokens(const std::string& source, const std::string& uri);
std::string qualifiedModuleAt(const std::string&, int, int, const std::string&);
std::string importedModuleForQualifier(const std::string&, const std::string&);
ImportBinding directImportBinding(const std::string&, const std::string&);
bool uriMatchesModule(const std::string&, const std::string&);

std::string importedHoverResult(const std::string& uri, const std::string& source,
                                int line, int character,
                                const std::map<std::string, std::string>& documents) {
    (void)uri;
    const std::string word = wordAt(source, line, character);
    if (word.empty()) return "null";
    std::string module = qualifiedModuleAt(source, line, character, word);
    ImportBinding direct = directImportBinding(source, word);
    std::string lookupName = word;
    if (module.empty() && direct.direct) {
        module = direct.module;
        lookupName = direct.exported;
    } else if (!module.empty()) {
        module = importedModuleForQualifier(source, module);
    }
    if (module.empty()) return "null";
    for (const auto& [otherUri, otherSource] : documents) {
        if (!uriMatchesModule(otherUri, module)) continue;
        kirn::DiagEngine diags;
        std::unique_ptr<kirn::sema::Checker> checker;
        auto body = kirn::driver::frontEnd(otherUri, otherSource, diags, checker);
        if (!checker) continue;
        for (const auto& stmt : body) {
            if (!stmt || stmt->name != lookupName || stmt->kind != kirn::ast::StKind::FuncDef) continue;
            const auto* sig = checker->funcSig(*stmt);
            if (!sig) continue;
            std::string label = "fn " + lookupName + "(";
            for (size_t i = 0; i < sig->params.size(); ++i) {
                if (i) label += ", ";
                if (i < sig->names.size() && !sig->names[i].empty()) label += sig->names[i] + ": ";
                label += sig->params[i] ? kirn::sema::toString(*sig->params[i]) : "unknown";
            }
            label += ") -> " + (sig->ret ? kirn::sema::toString(*sig->ret) : "none");
            std::vector<std::string> lines;
            std::stringstream input(otherSource); std::string text;
            while (std::getline(input, text)) lines.push_back(text);
            std::string docs;
            for (int i = static_cast<int>(stmt->span.line) - 2; i >= 0; --i) {
                std::string comment = lines[static_cast<size_t>(i)];
                size_t first = comment.find_first_not_of(" \t");
                if (first == std::string::npos || comment[first] != '#') break;
                comment = comment.substr(first + 1);
                if (!comment.empty() && comment.front() == ' ') comment.erase(0, 1);
                docs = comment + (docs.empty() ? "" : "\n") + docs;
            }
            std::string value = "```kirn\n" + label + "\n```";
            if (!docs.empty()) value += "\n\n" + docs;
            return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + Json{value}.dump() + "}}";
        }
    }
    return "null";
}

std::string importedSignatureResult(const std::string& name,
                                    const std::string& module,
                                    int active,
                                    const std::map<std::string, std::string>& documents) {
    for (const auto& [otherUri, otherSource] : documents) {
        if (!uriMatchesModule(otherUri, module)) continue;
        kirn::DiagEngine diags;
        std::unique_ptr<kirn::sema::Checker> checker;
        auto body = kirn::driver::frontEnd(otherUri, otherSource, diags, checker);
        if (!checker) continue;
        for (const auto& stmt : body) {
            if (!stmt || stmt->name != name || stmt->kind != kirn::ast::StKind::FuncDef) continue;
            const auto* sig = checker->funcSig(*stmt);
            if (!sig) continue;
            std::string label = name + "(";
            for (size_t i = 0; i < sig->params.size(); ++i) {
                if (i) label += ", ";
                if (i < sig->names.size() && !sig->names[i].empty()) label += sig->names[i] + ": ";
                label += sig->params[i] ? kirn::sema::toString(*sig->params[i]) : "unknown";
            }
            label += ") -> " + (sig->ret ? kirn::sema::toString(*sig->ret) : "none");
            return "{\"signatures\":[{\"label\":" + Json{label}.dump() +
                   "}],\"activeSignature\":0,\"activeParameter\":" +
                   std::to_string(active) + "}";
        }
    }
    return "null";
}

std::string importedModuleForQualifier(const std::string&, const std::string&);

std::string completionResult(const std::string& source, int line, int character,
                             const ModuleIndex& modules) {
    std::string memberModule;
    size_t lineStart = 0;
    for (int i = 0; i < line && lineStart < source.size(); ++i) {
        size_t nl = source.find('\n', lineStart);
        if (nl == std::string::npos) break;
        lineStart = nl + 1;
    }
    size_t cursor = std::min(lineStart + static_cast<size_t>(std::max(character, 0)), source.size());
    size_t dot = cursor;
    while (dot > lineStart && std::isspace(static_cast<unsigned char>(source[dot - 1]))) --dot;
    if (dot > lineStart && source[dot - 1] == '.') {
        std::string qualifier = wordAt(source, line, static_cast<int>(dot - lineStart - 2));
        if (!qualifier.empty()) memberModule = importedModuleForQualifier(source, qualifier);
    }
    std::string prefix = wordAt(source, line, character);
    static const char* words[] = {"fn","var","const","if","else","while","for","in","match","return","raise","try","catch","defer","struct","enum","trait","impl","import","pub","true","false","none","print","len","range","spawn","await"};
    std::set<std::string> labels;
    for (const char* word : words) labels.insert(word);
    for (const auto& [module, names] : modules) {
        labels.insert(module);
        if (memberModule.empty() || module == memberModule.substr(memberModule.rfind('.') + 1))
            for (const auto& name : names) labels.insert(name.name);
    }
    std::regex names("\\b(?:fn|var|const)\\s+([A-Za-z_][A-Za-z0-9_]*)");
    for (std::sregex_iterator it(source.begin(), source.end(), names), end; it != end; ++it) labels.insert((*it)[1].str());
    std::string items = "["; bool first = true;
    for (const auto& label : labels) {
        if (!prefix.empty() && label.rfind(prefix, 0) != 0) continue;
        if (!first) items += ",";
        first = false;
        items += "{\"label\":" + Json{label}.dump() + ",\"kind\":14,\"detail\":\"Kirn symbol\"}";
    }
    return "{\"isIncomplete\":false,\"items\":" + items + "]}";
}

std::string checkerCompletionResult(const std::string& uri, const std::string& source,
                                    int line, int character,
                                    const ModuleIndex& modules) {
    kirn::DiagEngine diags;
    std::unique_ptr<kirn::sema::Checker> checker;
    auto body = kirn::driver::frontEnd(uri, source, diags, checker);
    if (!checker) return completionResult(source, line, character, modules);
    std::string memberModule;
    size_t lineStart = 0;
    for (int i = 0; i < line && lineStart < source.size(); ++i) {
        size_t nl = source.find('\n', lineStart);
        if (nl == std::string::npos) break;
        lineStart = nl + 1;
    }
    size_t cursor = std::min(lineStart + static_cast<size_t>(std::max(character, 0)), source.size());
    size_t dot = cursor;
    while (dot > lineStart && std::isspace(static_cast<unsigned char>(source[dot - 1]))) --dot;
    if (dot > lineStart && source[dot - 1] == '.') {
        std::string qualifier = wordAt(source, line, static_cast<int>(dot - lineStart - 2));
        if (!qualifier.empty()) memberModule = importedModuleForQualifier(source, qualifier);
    }
    std::string prefix = wordAt(source, line, character);
    std::set<std::string> labels(checker->builtinNames().begin(), checker->builtinNames().end());
    std::map<std::string, std::string> details;
    auto addBinding = [&](const std::string& name, std::string detail) {
        if (name.empty()) return;
        labels.insert(name);
        if (!detail.empty()) details[name] = std::move(detail);
    };
    std::function<void(const std::vector<kirn::ast::StmtP>&)> collect;
    collect = [&](const std::vector<kirn::ast::StmtP>& statements) {
        for (const auto& stmt : statements) {
            if (!stmt) continue;
            if (!stmt->name.empty()) {
                if (stmt->kind == kirn::ast::StKind::FuncDef) {
                    if (const auto* sig = checker->funcSig(*stmt)) {
                std::string detail = "(";
                for (size_t i = 0; i < sig->params.size(); ++i) {
                    if (i) detail += ", ";
                    if (i < sig->names.size()) detail += sig->names[i] + ": ";
                        detail += sig->params[i] ? kirn::sema::toString(*sig->params[i]) : "unknown";
                }
                detail += ") -> " + (sig->ret ? kirn::sema::toString(*sig->ret) : "none");
                        addBinding(stmt->name, std::move(detail));
                        for (size_t i = 0; i < sig->names.size(); ++i) {
                            if (sig->names[i].empty()) continue;
                            std::string paramDetail = "parameter";
                            if (i < sig->params.size() && sig->params[i])
                                paramDetail += ": " + kirn::sema::toString(*sig->params[i]);
                            addBinding(sig->names[i], std::move(paramDetail));
                        }
                    } else addBinding(stmt->name, "Kirn function");
                } else addBinding(stmt->name, "Kirn symbol");
            }
            if (stmt->kind == kirn::ast::StKind::FuncDef) {
                for (const auto& param : stmt->params) {
                    std::string detail = "parameter";
                    if (param.type) detail += ": " + kirn::sema::toString(*checker->resolveType(param.type));
                    addBinding(param.name, std::move(detail));
                }
            }
            if ((stmt->kind == kirn::ast::StKind::VarDecl || stmt->kind == kirn::ast::StKind::ConstDecl) && stmt->target) {
                std::string detail = stmt->kind == kirn::ast::StKind::ConstDecl ? "constant" : "variable";
                if (stmt->declType) detail += ": " + kirn::sema::toString(*checker->resolveType(stmt->declType));
                else if (stmt->value) detail += ": " + kirn::sema::toString(*checker->typeOf(*stmt->value));
                addBinding(stmt->target->text, std::move(detail));
            }
            collect(stmt->body);
        }
    };
    collect(body);
    // Keep incomplete/error-recovered function headers useful to completion:
    // the lexer still gives us the parameter binding tokens even when the
    // checker cannot produce a complete signature.
    auto headerTokens = syntaxTokens(source, uri);
    for (size_t i = 0; i + 2 < headerTokens.size(); ++i) {
        if (headerTokens[i].text != "fn" || headerTokens[i + 1].kind != kirn::Tok::Ident) continue;
        size_t open = i + 2;
        while (open < headerTokens.size() && headerTokens[open].text != "(") ++open;
        if (open == headerTokens.size()) continue;
        for (size_t j = open + 1; j + 1 < headerTokens.size() && headerTokens[j].text != ")"; ++j) {
            if (headerTokens[j].kind == kirn::Tok::Ident && headerTokens[j + 1].text == ":" &&
                !kirn::isKeyword(headerTokens[j].text))
                addBinding(headerTokens[j].text, "parameter");
        }
    }
    for (const auto& [module, names] : modules) {
        labels.insert(module);
        if (memberModule.empty() || module == memberModule.substr(memberModule.rfind('.') + 1))
            for (const auto& name : names) labels.insert(name.name);
    }
    std::string items = "["; bool first = true;
    for (const auto& label : labels) {
        if (!prefix.empty() && label.rfind(prefix, 0) != 0) continue;
        if (!first) items += ",";
        first = false;
        std::string detail = details.count(label) ? details[label] : "Kirn symbol";
        items += "{\"label\":" + Json{label}.dump() + ",\"kind\":14,\"detail\":" + Json{detail}.dump() + "}";
    }
    return "{\"isIncomplete\":false,\"items\":" + items + "]}";
}

std::string signatureResult(const std::string& source, int line, int character) {
    size_t offset = 0, lineStart = 0;
    for (int i = 0; i < line && lineStart < source.size(); ++i) lineStart = source.find('\n', lineStart) + 1;
    offset = std::min(lineStart + static_cast<size_t>(std::max(character, 0)), source.size());
    size_t open = source.rfind('(', offset);
    if (open == std::string::npos) return "null";
    size_t nameEnd = open; while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(source[nameEnd - 1]))) --nameEnd;
    size_t nameStart = nameEnd; while (nameStart > 0 && (std::isalnum(static_cast<unsigned char>(source[nameStart - 1])) || source[nameStart - 1] == '_')) --nameStart;
    std::string name = source.substr(nameStart, nameEnd - nameStart);
    std::regex fn("\\bfn\\s+" + name + "\\s*\\(([^)]*)\\)\\s*(?:->\\s*([A-Za-z0-9_\\[\\]]+))?");
    std::smatch match; if (!std::regex_search(source, match, fn)) return "null";
    std::string label = name + "(" + match[1].str() + ")";
    if (match.size() > 2 && match[2].matched) label += " -> " + match[2].str();
    int active = 0; for (size_t i = open + 1; i < offset; ++i) if (source[i] == ',') ++active;
    return "{\"signatures\":[{\"label\":" + Json{label}.dump() + "}],\"activeSignature\":0,\"activeParameter\":" + std::to_string(active) + "}";
}

std::string qualifiedModuleAt(const std::string&, int, int, const std::string&);
std::string importedModuleForQualifier(const std::string&, const std::string&);
ImportBinding directImportBinding(const std::string&, const std::string&);
std::string importedSignatureResult(const std::string&, const std::string&, int,
                                    const std::map<std::string, std::string>&);

std::string checkerSignatureResult(const std::string& uri, const std::string& source,
                                   int line, int character,
                                   const std::map<std::string, std::string>& documents) {
    size_t lineStart = 0;
    for (int i = 0; i < line && lineStart < source.size(); ++i) lineStart = source.find('\n', lineStart) + 1;
    size_t offset = std::min(lineStart + static_cast<size_t>(std::max(character, 0)), source.size());
    size_t open = source.rfind('(', offset);
    if (open == std::string::npos) return signatureResult(source, line, character);
    size_t end = open; while (end > 0 && std::isspace(static_cast<unsigned char>(source[end - 1]))) --end;
    size_t begin = end; while (begin > 0 && (std::isalnum(static_cast<unsigned char>(source[begin - 1])) || source[begin - 1] == '_')) --begin;
    std::string name = source.substr(begin, end - begin);
    kirn::DiagEngine diags; std::unique_ptr<kirn::sema::Checker> checker;
    auto body = kirn::driver::frontEnd(uri, source, diags, checker);
    if (!checker) return signatureResult(source, line, character);
    for (const auto& stmt : body) {
        if (stmt->name != name || stmt->kind != kirn::ast::StKind::FuncDef) continue;
        const auto* sig = checker->funcSig(*stmt); if (!sig) break;
        std::string label = name + "(";
        for (size_t i = 0; i < sig->params.size(); ++i) {
            if (i) label += ", ";
            if (i < sig->names.size()) label += sig->names[i] + ": ";
            label += sig->params[i] ? kirn::sema::toString(*sig->params[i]) : "unknown";
        }
        label += ") -> " + (sig->ret ? kirn::sema::toString(*sig->ret) : "none");
        int active = 0; for (size_t i = open + 1; i < offset; ++i) if (source[i] == ',') ++active;
        return "{\"signatures\":[{\"label\":" + Json{label}.dump() + "}],\"activeSignature\":0,\"activeParameter\":" + std::to_string(active) + "}";
    }
    std::string module = qualifiedModuleAt(source, line,
                                           static_cast<int>(begin - lineStart), name);
    ImportBinding direct = directImportBinding(source, name);
    std::string lookupName = name;
    if (direct.direct) lookupName = direct.exported;
    if (module.empty() && direct.direct) module = direct.module;
    else if (!module.empty()) module = importedModuleForQualifier(source, module);
    if (!module.empty()) {
        int active = 0;
        for (size_t i = open + 1; i < offset; ++i) if (source[i] == ',') ++active;
        std::string imported = importedSignatureResult(lookupName, module, active, documents);
        if (imported != "null") return imported;
    }
    return signatureResult(source, line, character);
}

struct Occurrence { size_t offset; size_t length; int line; int character; };

std::vector<kirn::Token> syntaxTokens(const std::string& source, const std::string& uri) {
    kirn::DiagEngine diags;
    return kirn::Lexer(source, uri, diags).lexAll();
}

std::vector<Occurrence> occurrences(const std::string& source, const std::string& name) {
    std::vector<Occurrence> out;
    for (const auto& token : syntaxTokens(source, "<lsp>")) {
        if (token.kind != kirn::Tok::Ident || token.text != name) continue;
        out.push_back({0, token.text.size(), static_cast<int>(token.line) - 1,
                       static_cast<int>(token.col) - 1});
    }
    return out;
}

struct Declaration {
    std::string name;
    int line = 0;
    int character = 0;
    int kind = 13;
};

std::vector<Declaration> declarations(const std::string& source, const std::string& uri) {
    auto tokens = syntaxTokens(source, uri);
    std::vector<Declaration> out;
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].kind != kirn::Tok::Ident || tokens[i + 1].kind != kirn::Tok::Ident)
            continue;
        const std::string& keyword = tokens[i].text;
        int kind = keyword == "fn" ? 12 : keyword == "struct" ? 23 :
                   keyword == "enum" ? 10 : keyword == "trait" ? 11 : 13;
        if (keyword != "fn" && keyword != "var" && keyword != "const" &&
            keyword != "struct" && keyword != "enum" && keyword != "trait" &&
            keyword != "class") continue;
        out.push_back({tokens[i + 1].text, static_cast<int>(tokens[i + 1].line) - 1,
                       static_cast<int>(tokens[i + 1].col) - 1, kind});
    }
    // The parser is authoritative for declaration names, including forms whose
    // modifier sequence is more elaborate than the simple token pattern above.
    kirn::DiagEngine diags;
    std::unique_ptr<kirn::sema::Checker> checker;
    auto body = kirn::driver::frontEnd(uri, source, diags, checker);
    for (const auto& stmt : body) {
        if (!stmt || stmt->name.empty()) continue;
        auto hit = std::find_if(out.begin(), out.end(), [&](const Declaration& d) {
            return d.name == stmt->name && d.line >= static_cast<int>(stmt->span.line) - 1;
        });
        if (hit != out.end()) continue;
        int kind = stmt->kind == kirn::ast::StKind::FuncDef ? 12 :
                   stmt->kind == kirn::ast::StKind::StructDef ? 23 :
                   stmt->kind == kirn::ast::StKind::EnumDef ? 10 :
                   stmt->kind == kirn::ast::StKind::TraitDef ? 11 : 13;
        for (const auto& token : tokens) {
            if (token.kind == kirn::Tok::Ident && token.text == stmt->name &&
                token.line >= stmt->span.line &&
                (stmt->span.endLine == 0 || token.line <= stmt->span.endLine)) {
                out.push_back({stmt->name, static_cast<int>(token.line) - 1,
                               static_cast<int>(token.col) - 1, kind});
                break;
            }
        }
    }
    return out;
}

std::string identifierAt(const std::string& source, int line, int character) {
    return wordAt(source, line, character);
}

std::string qualifiedModuleAt(const std::string& source, int line, int character,
                              const std::string& name) {
    auto tokens = syntaxTokens(source, "<lsp>");
    for (size_t i = 1; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        int col = token.col ? static_cast<int>(token.col) - 1 : 0;
        if (token.kind != kirn::Tok::Ident || token.text != name ||
            static_cast<int>(token.line) != line + 1 ||
            character < col || character > col + static_cast<int>(name.size()))
            continue;
        if (tokens[i - 1].text != ".") continue;
        size_t begin = i - 1;
        while (begin >= 3 && tokens[begin - 2].text == "." &&
               tokens[begin - 3].kind == kirn::Tok::Ident) begin -= 2;
        if (begin == 0 || tokens[begin - 1].kind != kirn::Tok::Ident) continue;
        std::string module = tokens[begin - 1].text;
        for (size_t p = begin; p + 1 < i; p += 2)
            module += "." + tokens[p + 1].text;
        return module;
    }
    return {};
}

std::string importedModuleForQualifier(const std::string& source,
                                       const std::string& qualifier) {
    kirn::DiagEngine diags;
    auto tokens = kirn::Lexer(source, "<lsp>", diags).lexAll();
    auto body = kirn::Parser(tokens, diags).parseProgram();
    for (const auto& stmt : body) {
        if (!stmt || stmt->fromImport || stmt->moduleName.empty()) continue;
        std::string local = stmt->importAlias;
        if (local.empty()) local = stmt->moduleName;
        if (local == qualifier) return stmt->moduleName;
    }
    return qualifier;
}

std::vector<Occurrence> qualifiedOccurrences(const std::string& source,
                                             const std::string& module,
                                             const std::string& name) {
    std::vector<Occurrence> out;
    auto tokens = syntaxTokens(source, "<lsp>");
    for (size_t i = 1; i < tokens.size(); ++i) {
        if (tokens[i].kind != kirn::Tok::Ident || tokens[i].text != name ||
            tokens[i - 1].text != ".")
            continue;
        size_t begin = i - 1;
        while (begin >= 3 && tokens[begin - 2].text == "." &&
               tokens[begin - 3].kind == kirn::Tok::Ident) begin -= 2;
        if (begin == 0 || tokens[begin - 1].kind != kirn::Tok::Ident) continue;
        std::string actual = tokens[begin - 1].text;
        for (size_t p = begin; p + 1 < i; p += 2)
            actual += "." + tokens[p + 1].text;
        if (importedModuleForQualifier(source, actual) != module) continue;
        out.push_back({0, name.size(), static_cast<int>(tokens[i].line) - 1,
                       static_cast<int>(tokens[i].col) - 1});
    }
    return out;
}

ImportBinding directImportBinding(const std::string& source,
                                  const std::string& local) {
    kirn::DiagEngine diags;
    auto tokens = kirn::Lexer(source, "<lsp>", diags).lexAll();
    auto body = kirn::Parser(tokens, diags).parseProgram();
    for (const auto& stmt : body) {
        if (!stmt || !stmt->fromImport) continue;
        for (const auto& item : stmt->importItems) {
            std::string bound = item.alias.empty() ? item.name : item.alias;
            if (bound == local)
                return {stmt->moduleName, item.name, bound, true};
        }
    }
    return {};
}

std::string modulePathKey(std::string module) {
    for (char& c : module) if (c == '.') c = '/';
    return module + ".kn";
}

bool uriMatchesModule(const std::string& uri, const std::string& module) {
    std::string path = std::filesystem::path(uriToPath(uri)).generic_string();
    std::string suffix = "/" + modulePathKey(module);
    return path.size() >= suffix.size() &&
           path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void addUnique(std::vector<Occurrence>& dst, const Occurrence& hit) {
    auto same = [&](const Occurrence& old) {
        return old.line == hit.line && old.character == hit.character &&
               old.length == hit.length;
    };
    if (std::find_if(dst.begin(), dst.end(), same) == dst.end()) dst.push_back(hit);
}

std::string definitionResult(const std::string& uri, const std::string& source, int line, int character) {
    std::string name = identifierAt(source, line, character);
    if (name.empty()) return "null";
    auto decls = declarations(source, uri);
    auto it = std::find_if(decls.begin(), decls.end(), [&](const Declaration& d) { return d.name == name; });
    if (it == decls.end()) return "null";
    int dl = it->line, dc = it->character;
    return "{\"uri\":" + Json{uri}.dump() + ",\"range\":{\"start\":{\"line\":" +
           std::to_string(dl) + ",\"character\":" + std::to_string(dc) +
           "},\"end\":{\"line\":" + std::to_string(dl) + ",\"character\":" + std::to_string(dc + static_cast<int>(name.size())) + "}}}";
}

[[maybe_unused]] std::string referencesResult(const std::string& uri, const std::string& source, int line, int character) {
    std::string name = identifierAt(source, line, character);
    if (name.empty()) return "[]";
    std::string out = "["; bool first = true;
    for (const auto& hit : occurrences(source, name)) {
        if (!first) out += ",";
        first = false;
        out += "{\"uri\":" + Json{uri}.dump() + ",\"range\":{\"start\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character) + "},\"end\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character + static_cast<int>(hit.length)) + "}}}";
    }
    return out + "]";
}

std::string documentSymbols(const std::string& source) {
    auto decls = declarations(source, "<lsp>");
    std::string out = "["; bool first = true;
    for (const auto& decl : decls) {
        if (!first) out += ",";
        first = false;
        out += "{\"name\":" + Json{decl.name}.dump() + ",\"kind\":" + std::to_string(decl.kind) + ",\"range\":{\"start\":{\"line\":" + std::to_string(decl.line) + ",\"character\":" + std::to_string(decl.character) + "},\"end\":{\"line\":" + std::to_string(decl.line) + ",\"character\":" + std::to_string(decl.character + static_cast<int>(decl.name.size())) + "}},\"selectionRange\":{\"start\":{\"line\":" + std::to_string(decl.line) + ",\"character\":" + std::to_string(decl.character) + "},\"end\":{\"line\":" + std::to_string(decl.line) + ",\"character\":" + std::to_string(decl.character + static_cast<int>(decl.name.size())) + "}}}";
    }
    return out + "]";
}

ModuleIndex buildModuleIndex(const std::string& root) {
    ModuleIndex index;
    std::set<std::string> indexedUris;
    std::vector<std::filesystem::path> roots;
    if (!root.empty()) {
        // Keep the project/package roots ahead of the fallback stdlib so a
        // package can intentionally shadow a library module, matching the
        // driver's search order.
        roots.push_back(std::filesystem::path(root) / "pats");
        roots.push_back(std::filesystem::path(root) / "kirn_libs");
        roots.push_back(std::filesystem::path(root) / "kirn_libs" / "libs");
        // Project-local modules may live in an ordinary package directory
        // (for example `pkg/alpha.kn`), not only under a conventional library
        // root. Index the workspace after the explicit package roots so those
        // roots retain their deliberate search precedence.
        roots.push_back(std::filesystem::path(root));
        roots.push_back(std::filesystem::path(root) / "stdlib");
    }
    std::string global = kirn::driver::globalPkgDir();
    if (!global.empty()) roots.push_back(global);
    roots.push_back(std::filesystem::path("stdlib"));
    for (const auto& base : roots) {
        std::error_code ec;
        if (!std::filesystem::is_directory(base, ec)) continue;
        for (std::filesystem::recursive_directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            if (ec || !it->is_regular_file(ec) || it->path().extension() != ".kn") continue;
            std::string indexedUri = "file://" + std::filesystem::absolute(it->path()).generic_string();
            if (!indexedUris.insert(indexedUri).second) continue;
            std::ifstream file(it->path()); std::stringstream text; text << file.rdbuf();
            std::string source = text.str();
            std::vector<IndexedSymbol> names;
            kirn::DiagEngine diags;
            std::unique_ptr<kirn::sema::Checker> checker;
            auto body = kirn::driver::frontEnd(it->path().string(), source, diags, checker);
            for (const auto& stmt : body) {
                if (stmt && stmt->pub && stmt->kind == kirn::ast::StKind::FuncDef &&
                    !stmt->name.empty()) {
                    int line = stmt->span.line ? static_cast<int>(stmt->span.line) - 1 : 0;
                    int character = stmt->span.col ? static_cast<int>(stmt->span.col) - 1 : 0;
                    auto tokens = syntaxTokens(source, it->path().string());
                    for (const auto& token : tokens) {
                        if (token.kind == kirn::Tok::Ident && token.text == stmt->name &&
                            token.line >= stmt->span.line &&
                            (!stmt->span.endLine || token.line <= stmt->span.endLine)) {
                            line = token.line ? static_cast<int>(token.line) - 1 : 0;
                            character = token.col ? static_cast<int>(token.col) - 1 : 0;
                            break;
                        }
                    }
                    names.push_back({stmt->name,
                                     indexedUri,
                                     line, character});
                }
            }
            if (!names.empty()) {
                std::string key = it->path().stem().string();
                if (index.count(key)) {
                    std::error_code relEc;
                    auto relative = std::filesystem::relative(it->path(), base, relEc);
                    if (!relEc) {
                        key = relative.generic_string();
                        if (key.size() > 3 && key.compare(key.size() - 3, 3, ".kn") == 0)
                            key.erase(key.size() - 3);
                        for (char& c : key) if (c == '/') c = '.';
                    }
                    if (key.empty() || index.count(key)) {
                        std::string baseKey = key.empty() ? it->path().stem().string() : key;
                        for (size_t n = 2; index.count(key); ++n)
                            key = baseKey + "#" + std::to_string(n);
                    }
                }
                index[key] = std::move(names);
            }
        }
    }
    return index;
}

std::string workspaceSymbolsResult(const ModuleIndex& modules,
                                   const std::map<std::string, std::string>& open,
                                   const std::string& query) {
    std::string out = "["; bool first = true;
    for (const auto& [module, names] : modules) for (const auto& name : names) {
        if (!query.empty() && name.name.find(query) == std::string::npos && module.find(query) == std::string::npos) continue;
        if (!first) out += ",";
        first = false;
        out += "{\"name\":" + Json{name.name}.dump() + ",\"kind\":12,\"containerName\":" + Json{module}.dump() +
               ",\"location\":{\"uri\":" + Json{name.uri}.dump() +
               ",\"range\":{\"start\":{\"line\":" + std::to_string(name.line) +
               ",\"character\":" + std::to_string(name.character) +
               "},\"end\":{\"line\":" + std::to_string(name.line) +
               ",\"character\":" + std::to_string(name.character + static_cast<int>(name.name.size())) + "}}}}";
    }
    for (const auto& [uri, source] : open) {
        for (const auto& decl : declarations(source, uri)) {
            if (!query.empty() && decl.name.find(query) == std::string::npos) continue;
            if (!first) out += ",";
            first = false;
            out += "{\"name\":" + Json{decl.name}.dump() +
                   ",\"kind\":" + std::to_string(decl.kind) +
                   ",\"location\":{\"uri\":" + Json{uri}.dump() +
                   ",\"range\":{\"start\":{\"line\":" + std::to_string(decl.line) +
                   ",\"character\":" + std::to_string(decl.character) +
                   "},\"end\":{\"line\":" + std::to_string(decl.line) +
                   ",\"character\":" + std::to_string(decl.character + static_cast<int>(decl.name.size())) + "}}}}";
        }
    }
    return out + "]";
}

[[maybe_unused]] std::string renameResult(const std::string& uri, const std::string& source,
                        int line, int character, const std::string& newName) {
    static const std::set<std::string> reserved = {"fn","var","const","if","else","while","for","in","match","return","struct","enum","trait","impl","import","pub","true","false","none","self"};
    std::string name = identifierAt(source, line, character);
    if (name.empty() || reserved.count(name) || reserved.count(newName) || !std::regex_match(newName, std::regex("[A-Za-z_][A-Za-z0-9_]*"))) return "null";
    std::string edits = "["; bool first = true;
    for (const auto& hit : occurrences(source, name)) {
        if (!first) edits += ",";
        first = false;
        edits += "{\"range\":{\"start\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character) + "},\"end\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character + static_cast<int>(hit.length)) + "}},\"newText\":" + Json{newName}.dump() + "}";
    }
    return "{\"changes\":{" + Json{uri}.dump() + ":" + edits + "]}}";
}

std::string workspaceDefinition(const std::string& uri, const std::string& source,
                                int line, int character,
                                const std::map<std::string, std::string>& documents) {
    std::string local = definitionResult(uri, source, line, character);
    std::string name = identifierAt(source, line, character);
    std::string module = qualifiedModuleAt(source, line, character, name);
    ImportBinding binding = directImportBinding(source, name);
    std::string exported = name;
    bool direct = module.empty() && binding.direct;
    if (!module.empty()) module = importedModuleForQualifier(source, module);
    if (direct) { module = binding.module; exported = binding.exported; }
    if (!module.empty()) {
        for (const auto& [otherUri, otherSource] : documents) {
            if (!uriMatchesModule(otherUri, module))
                continue;
            for (const auto& decl : declarations(otherSource, otherUri)) {
                if (decl.name != exported) continue;
                return "{\"uri\":" + Json{otherUri}.dump() +
                       ",\"range\":{\"start\":{\"line\":" + std::to_string(decl.line) +
                       ",\"character\":" + std::to_string(decl.character) +
                       "},\"end\":{\"line\":" + std::to_string(decl.line) +
                       ",\"character\":" + std::to_string(decl.character + static_cast<int>(name.size())) + "}}}";
            }
        }
        return "null";
    }
    if (local != "null" && !direct) return local;
    for (const auto& [otherUri, otherSource] : documents) {
        auto decls = declarations(otherSource, otherUri);
        auto it = std::find_if(decls.begin(), decls.end(), [&](const Declaration& decl) {
            return decl.name == name;
        });
        if (it == decls.end()) continue;
        int dl = it->line, dc = it->character;
        return "{\"uri\":" + Json{otherUri}.dump() + ",\"range\":{\"start\":{\"line\":" + std::to_string(dl) + ",\"character\":" + std::to_string(dc) + "},\"end\":{\"line\":" + std::to_string(dl) + ",\"character\":" + std::to_string(dc + static_cast<int>(name.size())) + "}}}";
    }
    return "null";
}

std::string workspaceReferences(const std::string& source, int line, int character,
                               const std::map<std::string, std::string>& documents) {
    std::string name = identifierAt(source, line, character); if (name.empty()) return "[]";
    std::string module = qualifiedModuleAt(source, line, character, name);
    ImportBinding binding = directImportBinding(source, name);
    bool direct = module.empty() && binding.direct;
    std::string exported = direct ? binding.exported : name;
    if (!module.empty()) module = importedModuleForQualifier(source, module);
    if (direct) module = binding.module;
    std::string out = "["; bool first = true;
    for (const auto& [uri, text] : documents) {
        std::vector<Occurrence> hits;
        if (!module.empty()) {
            if (!direct && uriMatchesModule(uri, module))
                for (const auto& decl : declarations(text, uri))
                    if (decl.name == exported)
                        addUnique(hits, {0, exported.size(), decl.line, decl.character});
            ImportBinding localBinding = directImportBinding(text, name);
            if (direct && localBinding.direct && localBinding.module == module &&
                localBinding.exported == exported) {
                for (const auto& imported : occurrences(text, name)) addUnique(hits, imported);
            }
            auto qualified = qualifiedOccurrences(text, module, name);
            for (const auto& hit : qualified) addUnique(hits, hit);
        } else {
            for (const auto& hit : occurrences(text, name)) addUnique(hits, hit);
        }
        for (const auto& hit : hits) {
        if (!first) out += ",";
        first = false;
        out += "{\"uri\":" + Json{uri}.dump() + ",\"range\":{\"start\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character) + "},\"end\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character + static_cast<int>(hit.length)) + "}}}";
        }
    }
    return out + "]";
}

std::string workspaceRename(const std::string& source, int line, int character,
                            const std::string& newName,
                            const std::map<std::string, std::string>& documents) {
    std::string name = identifierAt(source, line, character);
    if (name.empty() || !std::regex_match(newName, std::regex("[A-Za-z_][A-Za-z0-9_]*"))) return "null";
    std::string module = qualifiedModuleAt(source, line, character, name);
    ImportBinding binding = directImportBinding(source, name);
    bool direct = module.empty() && binding.direct;
    std::string exported = direct ? binding.exported : name;
    if (!module.empty()) module = importedModuleForQualifier(source, module);
    if (direct) module = binding.module;
    std::string changes = "{"; bool firstUri = true;
    for (const auto& [uri, text] : documents) {
        std::vector<Occurrence> hits;
        if (!module.empty()) {
            if (!direct && uriMatchesModule(uri, module))
                for (const auto& decl : declarations(text, uri))
                    if (decl.name == exported)
                        addUnique(hits, {0, exported.size(), decl.line, decl.character});
            ImportBinding localBinding = directImportBinding(text, name);
            if (direct && localBinding.direct && localBinding.module == module &&
                localBinding.exported == exported) {
                for (const auto& imported : occurrences(text, name)) addUnique(hits, imported);
            }
            auto qualified = qualifiedOccurrences(text, module, name);
            for (const auto& hit : qualified) addUnique(hits, hit);
        } else {
            for (const auto& hit : occurrences(text, name)) addUnique(hits, hit);
        }
        if (hits.empty()) continue;
        if (!firstUri) changes += ",";
        firstUri = false;
        changes += Json{uri}.dump() + ":["; bool first = true;
        for (const auto& hit : hits) {
            if (!first) changes += ",";
            first = false;
            changes += "{\"range\":{\"start\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character) + "},\"end\":{\"line\":" + std::to_string(hit.line) + ",\"character\":" + std::to_string(hit.character + static_cast<int>(hit.length)) + "}},\"newText\":" + Json{newName}.dump() + "}";
        }
        changes += "]";
    }
    changes += "}";
    return "{\"changes\":" + changes + "}";
}

struct SemanticToken { int line; int col; int length; int type; int modifiers; };

[[maybe_unused]] std::string semanticTokensResult(const std::string& source) {
    std::vector<SemanticToken> tokens;
    std::regex words("[A-Za-z_][A-Za-z0-9_]*|[0-9]+|\"[^\"]*\"");
    static const std::set<std::string> keywords = {"fn","var","const","if","else","while","for","in","match","return","raise","try","catch","defer","struct","enum","trait","impl","import","pub","true","false","none","self"};
    for (std::sregex_iterator it(source.begin(), source.end(), words), end; it != end; ++it) {
        size_t offset = static_cast<size_t>(it->position()); int line = 0, col = 0;
        for (size_t i = 0; i < offset; ++i) { if (source[i] == '\n') { ++line; col = 0; } else ++col; }
        std::string text = it->str(); int type = 0;
        if (!text.empty() && text.front() == '"') type = 5;
        else if (std::isdigit(static_cast<unsigned char>(text.front()))) type = 4;
        else if (keywords.count(text)) type = 3;
        else {
            size_t next = offset + text.size(); while (next < source.size() && std::isspace(static_cast<unsigned char>(source[next]))) ++next;
            if (next < source.size() && source[next] == '(') type = 1;
            if (text == "Int" || text == "Float" || text == "Bool" || text == "Str" || text == "String" || text == "Char") type = 2;
        }
        tokens.push_back({line, col, static_cast<int>(text.size()), type, 0});
    }
    std::sort(tokens.begin(), tokens.end(), [](const auto& a, const auto& b) { return a.line == b.line ? a.col < b.col : a.line < b.line; });
    std::string data = "["; int prevLine = 0, prevCol = 0; bool first = true;
    for (const auto& token : tokens) {
        if (!first) data += ",";
        first = false;
        int dl = token.line - prevLine; int dc = dl == 0 ? token.col - prevCol : token.col;
        data += std::to_string(dl) + "," + std::to_string(dc) + "," + std::to_string(token.length) + "," + std::to_string(token.type) + "," + std::to_string(token.modifiers);
        prevLine = token.line; prevCol = token.col;
    }
    return "{\"data\":" + data + "]}";
}

std::string checkerSemanticTokenData(const std::string& uri, const std::string& source) {
    kirn::DiagEngine diags; std::unique_ptr<kirn::sema::Checker> checker;
    kirn::driver::frontEnd(uri, source, diags, checker);
    std::set<std::string> importedFunctions;
    {
        kirn::DiagEngine importDiags;
        auto importTokens = kirn::Lexer(source, uri, importDiags).lexAll();
        auto importBody = kirn::Parser(importTokens, importDiags).parseProgram();
        for (const auto& stmt : importBody) {
            if (!stmt) continue;
            if (stmt->fromImport) {
                for (const auto& item : stmt->importItems)
                    importedFunctions.insert(item.alias.empty() ? item.name : item.alias);
            } else if (!stmt->moduleName.empty()) {
            }
        }
    }
    kirn::DiagEngine lexDiags;
    auto tokens = kirn::Lexer(source, uri, lexDiags).lexAll();
    std::map<std::pair<uint32_t, uint32_t>, kirn::sema::Checker::ResolvedIdent> resolved;
    if (checker) for (const auto& ident : checker->resolvedIdentifiers())
        resolved[{ident.span.line, ident.span.col}] = ident;
    std::vector<SemanticToken> semantic;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (token.kind == kirn::Tok::Eof || token.kind == kirn::Tok::Newline || token.kind == kirn::Tok::Indent || token.kind == kirn::Tok::Dedent) continue;
        int type = 0;
        if (token.kind == kirn::Tok::Int || token.kind == kirn::Tok::Float) type = 4;
        else if (token.kind == kirn::Tok::StrNormal || token.kind == kirn::Tok::StrRaw || token.kind == kirn::Tok::StrByte || token.kind == kirn::Tok::StrC) type = 5;
        else if (token.kind == kirn::Tok::Ident && kirn::isKeyword(token.text)) type = 3;
        else if (token.kind == kirn::Tok::Ident) {
            auto it = resolved.find({token.line, token.col});
            if (it != resolved.end()) {
                using SK = kirn::sema::SymK;
                if (it->second.kind == SK::Func || it->second.builtin) type = 1;
                else if (it->second.kind == SK::Struct || it->second.kind == SK::EnumName ||
                         it->second.kind == SK::Trait) type = 2;
            }
            if (type != 0) {
                // resolved checker data is authoritative
            } else if (importedFunctions.count(token.text)) {
                type = 1;
            } else if (!token.text.empty() && std::isupper(static_cast<unsigned char>(token.text.front()))) {
                type = 2;
            }
        }
        if (token.kind == kirn::Tok::Ident && type == 0) {
            size_t next = i + 1; while (next < tokens.size() && (tokens[next].kind == kirn::Tok::Newline || tokens[next].kind == kirn::Tok::Indent)) ++next;
            if (next < tokens.size() && tokens[next].text == "(") type = 1;
        }
        int modifiers = 0;
        if (token.kind == kirn::Tok::Ident && i > 0) {
            const auto& previous = tokens[i - 1].text;
            if (previous == "fn" || previous == "struct" || previous == "enum" || previous == "trait") modifiers |= 1;
            if (previous == "var") modifiers |= 4;
            if (previous == "const") modifiers |= 2;
        }
        if (token.kind == kirn::Tok::Ident) {
            auto it = resolved.find({token.line, token.col});
            if (it != resolved.end()) {
                using SK = kirn::sema::SymK;
                if (it->second.kind == SK::Var || it->second.kind == SK::Param ||
                    it->second.kind == SK::Const)
                    modifiers |= it->second.mut ? 4 : 2;
            }
        }
        semantic.push_back({static_cast<int>(token.line ? token.line - 1 : 0), static_cast<int>(token.col ? token.col - 1 : 0), static_cast<int>(token.text.size()), type, modifiers});
    }
    std::string data = "["; int prevLine = 0, prevCol = 0; bool first = true;
    for (const auto& token : semantic) {
        if (!first) data += ",";
        first = false;
        int dl = token.line - prevLine; int dc = dl == 0 ? token.col - prevCol : token.col;
        data += std::to_string(dl) + "," + std::to_string(dc) + "," + std::to_string(token.length) + "," + std::to_string(token.type) + "," + std::to_string(token.modifiers);
        prevLine = token.line; prevCol = token.col;
    }
    return data + "]";
}

std::string semanticTokenResultId(const std::string& uri, const std::string& data) {
    return std::to_string(std::hash<std::string>{}(uri + "\n" + data));
}

std::string inlayHintsResult(const std::string& source) {
    std::regex bindings("\\b(?:var|const)\\s+([A-Za-z_][A-Za-z0-9_]*)\\s*=");
    std::string out = "["; bool first = true;
    for (std::sregex_iterator it(source.begin(), source.end(), bindings), end; it != end; ++it) {
        size_t offset = static_cast<size_t>(it->position()) + it->str().find((*it)[1].str()) + (*it)[1].str().size();
        int line = 0, col = 0; for (size_t i = 0; i < offset; ++i) { if (source[i] == '\n') { ++line; col = 0; } else ++col; }
        if (!first) out += ",";
        first = false;
        out += "{\"position\":{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(col) + "},\"label\":\": inferred\",\"kind\":1}";
    }
    return out + "]";
}

std::string checkerInlayHintsResult(const std::string& uri, const std::string& source) {
    kirn::DiagEngine diags; std::unique_ptr<kirn::sema::Checker> checker;
    auto body = kirn::driver::frontEnd(uri, source, diags, checker);
    if (!checker) return inlayHintsResult(source);
    std::string out = "["; bool first = true;
    std::function<void(const std::vector<kirn::ast::StmtP>&)> walk;
    walk = [&](const std::vector<kirn::ast::StmtP>& statements) {
        for (const auto& stmt : statements) {
            if ((stmt->kind == kirn::ast::StKind::VarDecl || stmt->kind == kirn::ast::StKind::ConstDecl) && !stmt->declType && stmt->value) {
                auto type = checker->typeOf(*stmt->value);
                if (type && stmt->target) {
                    const auto& span = stmt->target->span;
                    if (!first) out += ",";
                    first = false;
                    out += "{\"position\":{\"line\":" + std::to_string(span.endLine ? span.endLine - 1 : 0) + ",\"character\":" + std::to_string(span.endCol ? span.endCol - 1 : 0) + "},\"label\":" + Json{": " + kirn::sema::toString(*type)}.dump() + ",\"kind\":1}";
                }
            }
            if (stmt->kind == kirn::ast::StKind::For && stmt->pat &&
                stmt->pat->kind == kirn::ast::PatKind::Bind &&
                !stmt->exprs.empty()) {
                auto type = checker->forBindingType(*stmt);
                if (type && !type->isUnknown() && !type->isError()) {
                    const auto& span = stmt->pat->span;
                    if (!first) out += ",";
                    first = false;
                    out += "{\"position\":{\"line\":" + std::to_string(span.endLine ? span.endLine - 1 : 0) + ",\"character\":" + std::to_string(span.endCol ? span.endCol - 1 : 0) + "},\"label\":" + Json{": " + kirn::sema::toString(*type)}.dump() + ",\"kind\":1}";
                }
            }
            if (!stmt->body.empty()) walk(stmt->body);
            if (!stmt->elseBody.empty()) walk(stmt->elseBody);
        }
    };
    walk(body);
    return out + "]";
}

std::string normalizeFormatText(const std::string& text) {
    static const std::vector<std::string> operators = {
        "<<=", ">>=", "..=", ".?.", "**", "//", "==", "!=", "<=", ">=",
        "<<", ">>", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
        "->", "<-", "..", "=>", "??", "|>"
    };
    std::string out;
    bool inString = false, escaped = false;
    char quote = 0;
    for (size_t i = 0; i < text.size();) {
        char c = text[i];
        if (inString) {
            out.push_back(c); ++i;
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == quote) inString = false;
            continue;
        }
        if (c == '#') { out.append(text.substr(i)); break; }
        if (c == '"' || c == '\'') { inString = true; quote = c; out.push_back(c); ++i; continue; }
        if (c == ',') {
            while (!out.empty() && out.back() == ' ') out.pop_back();
            out.push_back(','); ++i;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
            if (i < text.size() && text[i] != ')' && text[i] != ']' && text[i] != '}') out.push_back(' ');
            continue;
        }
        std::string op;
        for (const auto& candidate : operators)
            if (text.compare(i, candidate.size(), candidate) == 0) { op = candidate; break; }
        if (op.empty() && std::string("=+-*/%&|^<>?!").find(c) != std::string::npos) op = std::string(1, c);
        if (!op.empty()) {
            bool unary = (op == "+" || op == "-" || op == "~") &&
                         (out.empty() || std::string("([{,:=+-*/%&|^<>?!").find(out.back()) != std::string::npos);
            if (!unary) {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                if (!out.empty()) out.push_back(' ');
            }
            out += op; i += op.size();
            if (!unary) {
                while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
                if (i < text.size()) out.push_back(' ');
            }
            continue;
        }
        out.push_back(c); ++i;
    }
    return out;
}

std::string formatSourceLsp(const std::string& source) {
    std::stringstream input(source), output;
    std::string line; int indent = 0;
    bool sawTopLevelItem = false;
    bool lastOutputBlank = false;
    while (std::getline(input, line)) {
        size_t first = line.find_first_not_of(" \t");
        std::string text = first == std::string::npos ? std::string{} : line.substr(first);
        text = normalizeFormatText(text);
        bool inString = false, escaped = false, inComment = false;
        int opens = 0, closes = 0;
        for (char c : text) {
            if (inComment) continue;
            if (inString) {
                if (escaped) escaped = false;
                else if (c == '\\') escaped = true;
                else if (c == '"') inString = false;
                continue;
            }
            if (c == '#') { inComment = true; continue; }
            if (c == '"') { inString = true; continue; }
            if (c == '{') ++opens;
            else if (c == '}') ++closes;
        }
        int leadingCloses = 0;
        for (char c : text) {
            if (c == '}') ++leadingCloses;
            else if (!std::isspace(static_cast<unsigned char>(c))) break;
        }
        if (leadingCloses) indent = std::max(0, indent - leadingCloses);
        bool topLevelItem = indent == 0 && !text.empty() && text.front() != '#' &&
                            text.front() != '}';
        if (topLevelItem && sawTopLevelItem && !lastOutputBlank)
            output << '\n';
        if (!text.empty()) {
            output << std::string(static_cast<size_t>(indent) * 4, ' ') << text;
            lastOutputBlank = false;
            if (topLevelItem) sawTopLevelItem = true;
        } else {
            lastOutputBlank = true;
        }
        indent = std::max(0, indent + opens - closes + leadingCloses);
        if (!input.eof()) output << '\n';
    }
    return output.str();
}

std::string codeActionsResult(const std::string& uri, const std::string& source) {
    kirn::DiagEngine diags;
    kirn::driver::frontEnd(uri, source, diags);
    std::vector<kirn::FixIt> fixes;
    for (const auto& d : diags.diags()) for (const auto& fix : d.fixIts) {
        auto duplicate = std::find_if(fixes.begin(), fixes.end(), [&](const kirn::FixIt& prior) {
            return prior.range.line == fix.range.line && prior.range.col == fix.range.col &&
                   prior.range.endLine == fix.range.endLine && prior.range.endCol == fix.range.endCol &&
                   prior.replacement == fix.replacement;
        });
        if (duplicate == fixes.end()) fixes.push_back(fix);
    }
    std::sort(fixes.begin(), fixes.end(), [](const kirn::FixIt& a, const kirn::FixIt& b) {
        return std::tie(a.range.line, a.range.col, a.range.endLine, a.range.endCol) <
               std::tie(b.range.line, b.range.col, b.range.endLine, b.range.endCol);
    });
    std::string actions = "["; bool first = true;
    for (const auto& fix : fixes) {
        if (!first) actions += ",";
        first = false;
        actions += "{\"title\":\"Apply Kirn fix\",\"kind\":\"quickfix\",\"edit\":{\"changes\":{" + Json{uri}.dump() + ":[{\"range\":{\"start\":{\"line\":" + std::to_string(fix.range.line ? fix.range.line - 1 : 0) + ",\"character\":" + std::to_string(fix.range.col ? fix.range.col - 1 : 0) + "},\"end\":{\"line\":" + std::to_string(fix.range.endLine ? fix.range.endLine - 1 : 0) + ",\"character\":" + std::to_string(fix.range.endCol ? fix.range.endCol - 1 : 0) + "}},\"newText\":" + Json{fix.replacement}.dump() + "}]}}}";
    }
    if (!fixes.empty()) {
        if (!first) actions += ",";
        actions += "{\"title\":\"Fix all Kirn diagnostics\",\"kind\":\"source.fixAll\",\"edit\":{\"changes\":{" + Json{uri}.dump() + ":[";
        for (size_t i = 0; i < fixes.size(); ++i) {
            if (i) actions += ",";
            const auto& fix = fixes[i];
            actions += "{\"range\":{\"start\":{\"line\":" + std::to_string(fix.range.line ? fix.range.line - 1 : 0) + ",\"character\":" + std::to_string(fix.range.col ? fix.range.col - 1 : 0) + "},\"end\":{\"line\":" + std::to_string(fix.range.endLine ? fix.range.endLine - 1 : 0) + ",\"character\":" + std::to_string(fix.range.endCol ? fix.range.endCol - 1 : 0) + "}},\"newText\":" + Json{fix.replacement}.dump() + "}";
        }
        actions += "]}}}";
    }
    return actions + "]";
}

}  // namespace

int runStdio(std::istream& in, std::ostream& out, const std::string& logPath) {
    std::ofstream log;
    if (!logPath.empty()) log.open(logPath, std::ios::app);
    bool shutdown = false;
    std::map<std::string, std::string> open;
    std::string root;
    kirn::sema::LintConfig lint;
    ModuleIndex modules;
    std::map<std::string, std::string> analysisCache;
    std::map<std::string, std::string> moduleSources;
    std::map<std::string, std::string> semanticResults;
    std::map<std::string, std::string> semanticResultIds;
    std::map<std::string, std::set<std::string>> reverseDeps;
    std::function<void(const std::string&, const std::string&, std::set<std::string>&)> publishTree;
    publishTree = [&](const std::string& uri, const std::string& source,
                      std::set<std::string>& visited) {
        if (!visited.insert(uri).second) return;
        moduleSources[uri] = source;
        auto cached = analysisCache.find(uri);
        if (cached != analysisCache.end() && cached->second == source) return;
        analysisCache[uri] = source;
        auto external = externalModuleInterfaces(uri, source, root, open);
        publishDiagnostics(out, uri, source, lint, external);
        std::vector<std::string> imports;
        kirn::driver::collectImports(uri, source, imports);
        std::vector<std::string> dirs = kirn::driver::libDirsFor(root.empty() ? uri : root);
        for (const auto& name : imports) {
            std::string path, text;
            if (!kirn::driver::resolveSource(name, dirs, path, text)) continue;
            std::string importedUri = "file://" + path;
            auto openIt = open.find(importedUri);
            if (openIt != open.end()) text = openIt->second;
            reverseDeps[importedUri].insert(uri);
            publishTree(importedUri, text, visited);
        }
    };
    std::string body;
    while (readFrame(in, body)) {
        if (log) log << "<- " << body << '\n';
        Json msg; try { msg = Parser(body).parse(); } catch (...) { continue; }
        const Json* method = msg.get("method");
        if (!method || !std::holds_alternative<std::string>(method->value)) continue;
        const std::string& name = std::get<std::string>(method->value);
        const Json* params = msg.get("params");
        const Json* id = msg.get("id");
        auto reply = [&](const std::string& result) {
            if (!id) return;
            std::string response = "{\"jsonrpc\":\"2.0\",\"id\":" + id->dump() + ",\"result\":" + result + "}";
            if (log) log << "-> " << response << '\n';
            writeFrame(out, response);
        };
        if (name == "initialize") {
            const Json* rootUri = params ? params->get("rootUri") : nullptr;
            std::string rootUriText = stringValue(rootUri);
            if (rootUriText.empty() && params) {
                const Json* folders = params->get("workspaceFolders");
                if (folders && std::holds_alternative<Json::Array>(folders->value) && !std::get<Json::Array>(folders->value).empty())
                    rootUriText = stringValue(std::get<Json::Array>(folders->value).front().get("uri"));
            }
            if (rootUriText.rfind("file://", 0) == 0) {
                root = uriToPath(rootUriText);
                lint = readLintConfig(root);
                modules = buildModuleIndex(root);
            }
            reply("{\"capabilities\":{\"textDocumentSync\":{\"openClose\":true,\"change\":2},\"hoverProvider\":true,\"completionProvider\":{\"triggerCharacters\":[\".\"]},\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]},\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":[\"variable\",\"function\",\"type\",\"keyword\",\"number\",\"string\"],\"tokenModifiers\":[\"declaration\",\"readonly\",\"mutable\"]},\"full\":{\"delta\":true}},\"inlayHintProvider\":{\"resolveProvider\":false},\"documentFormattingProvider\":true,\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\",\"source.fixAll\"]},\"workspaceSymbolProvider\":true}}");
        } else if (name == "initialized") {
            writeFrame(out, "{\"jsonrpc\":\"2.0\",\"id\":\"kirn-watch\",\"method\":\"client/registerCapability\",\"params\":{\"registrations\":[{\"id\":\"kirn-watch\",\"method\":\"workspace/didChangeWatchedFiles\",\"registerOptions\":{\"watchers\":[{\"globPattern\":\"**/*.kn\"}]}}]}}");
        } else if (name == "$/cancelRequest") {
            continue;
        } else if (name == "textDocument/hover" && params) {
            const Json* doc = params->get("textDocument");
            const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            std::string imported = importedHoverResult(uri, open[uri], line, character, moduleSources);
            reply(imported == "null" ? checkerHoverResult(uri, open[uri], line, character) : imported);
        } else if (name == "textDocument/completion" && params) {
            const Json* doc = params->get("textDocument");
            const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            reply(checkerCompletionResult(uri, open[uri], line, character, modules));
        } else if (name == "textDocument/signatureHelp" && params) {
            const Json* doc = params->get("textDocument");
            const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            reply(checkerSignatureResult(uri, open[uri], line, character, moduleSources));
        } else if (name == "textDocument/definition" && params) {
            const Json* doc = params->get("textDocument"); const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            reply(workspaceDefinition(uri, open[uri], line, character, moduleSources));
        } else if (name == "textDocument/references" && params) {
            const Json* doc = params->get("textDocument"); const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            reply(workspaceReferences(open[uri], line, character, moduleSources));
        } else if (name == "textDocument/prepareRename" && params) {
            const Json* doc = params->get("textDocument"); const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            std::string name = identifierAt(open[uri], line, character);
            reply(name.empty() ? "null" : "{\"range\":{\"start\":{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(character - static_cast<int>(name.size())) + "},\"end\":{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(character) + "}}}");
        } else if (name == "textDocument/rename" && params) {
            const Json* doc = params->get("textDocument"); const Json* pos = params->get("position");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            std::string newName = stringValue(params->get("newName"));
            int line = pos && pos->get("line") && std::holds_alternative<double>(pos->get("line")->value) ? static_cast<int>(std::get<double>(pos->get("line")->value)) : 0;
            int character = pos && pos->get("character") && std::holds_alternative<double>(pos->get("character")->value) ? static_cast<int>(std::get<double>(pos->get("character")->value)) : 0;
            reply(workspaceRename(open[uri], line, character, newName, moduleSources));
        } else if (name == "textDocument/documentSymbol" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            reply(documentSymbols(open[uri]));
        } else if (name == "workspace/symbol" && params) {
            reply(workspaceSymbolsResult(modules, open, stringValue(params->get("query"))));
        } else if (name == "textDocument/semanticTokens/full" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            std::string data = checkerSemanticTokenData(uri, open[uri]);
            std::string resultId = semanticTokenResultId(uri, data);
            semanticResults[uri] = data;
            semanticResultIds[uri] = resultId;
            reply("{\"resultId\":" + Json{resultId}.dump() + ",\"data\":" + data + "}");
        } else if (name == "textDocument/semanticTokens/full/delta" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            std::string data = checkerSemanticTokenData(uri, open[uri]);
            std::string resultId = semanticTokenResultId(uri, data);
            const Json* previous = params->get("previousResultId");
            std::string previousId = stringValue(previous);
            if (previousId == semanticResultIds[uri]) {
                reply("{\"resultId\":" + Json{resultId}.dump() + ",\"edits\":[]}");
            } else {
                size_t oldCount = 0;
                if (!semanticResults[uri].empty()) {
                    std::string old = semanticResults[uri];
                    for (char c : old) if (c == ',') ++oldCount;
                    oldCount = old == "[]" ? 0 : oldCount + 1;
                }
                reply("{\"resultId\":" + Json{resultId}.dump() +
                      ",\"edits\":[{\"start\":0,\"deleteCount\":" + std::to_string(oldCount) +
                      ",\"data\":" + data + "}]}");
            }
            semanticResults[uri] = data;
            semanticResultIds[uri] = resultId;
        } else if (name == "textDocument/inlayHint" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            reply(checkerInlayHintsResult(uri, open[uri]));
        } else if (name == "textDocument/formatting" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            std::string formatted = formatSourceLsp(open[uri]);
            reply("[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":999999,\"character\":0}},\"newText\":" + Json{formatted}.dump() + "}]");
        } else if (name == "textDocument/codeAction" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            reply(codeActionsResult(uri, open[uri]));
        } else if (name == "textDocument/didOpen" && params) {
            const Json* doc = params->get("textDocument");
            if (doc) {
                std::string uri = stringValue(doc->get("uri"));
                open[uri] = stringValue(doc->get("text"));
                std::set<std::string> visited;
                publishTree(uri, open[uri], visited);
            }
        } else if (name == "textDocument/didChange" && params) {
            const Json* doc = params->get("textDocument");
            const Json* changes = params->get("contentChanges");
            if (doc && changes && std::holds_alternative<Json::Array>(changes->value)) {
                std::string uri = stringValue(doc->get("uri"));
                const auto& array = std::get<Json::Array>(changes->value);
                if (!array.empty()) applyContentChanges(open[uri], *changes);
                std::set<std::string> visited;
                publishTree(uri, open[uri], visited);
                std::set<std::string> invalidated;
                std::function<void(const std::string&)> invalidate = [&](const std::string& changed) {
                    if (!invalidated.insert(changed).second) return;
                    analysisCache.erase(changed);
                    auto it = reverseDeps.find(changed);
                    if (it == reverseDeps.end()) return;
                    for (const auto& dependent : it->second) {
                        invalidate(dependent);
                        auto sourceIt = moduleSources.find(dependent);
                        if (sourceIt != moduleSources.end()) {
                            std::set<std::string> depVisited;
                            publishTree(dependent, sourceIt->second, depVisited);
                        }
                    }
                };
                invalidate(uri);
            }
        } else if (name == "textDocument/didClose" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            open.erase(uri);
            writeFrame(out, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":" + Json{uri}.dump() + ",\"diagnostics\":[]}}");
        } else if (name == "workspace/didChangeConfiguration") {
            lint = readLintConfig(root);
            analysisCache.clear();
            for (const auto& [uri, source] : open) {
                std::set<std::string> visited;
                publishTree(uri, source, visited);
            }
        } else if (name == "workspace/didChangeWatchedFiles") {
            modules = buildModuleIndex(root);
            analysisCache.clear();
            for (const auto& [uri, source] : open) {
                std::set<std::string> visited;
                publishTree(uri, source, visited);
            }
        } else if (name == "shutdown") {
            shutdown = true; reply("null");
        } else if (name == "exit") {
            return shutdown ? 0 : 1;
        } else if (id) {
            std::string response = "{\"jsonrpc\":\"2.0\",\"id\":" + id->dump() + ",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}";
            if (log) log << "-> " << response << '\n';
            writeFrame(out, response);
        }
    }
    return shutdown ? 0 : 0;
}

}  // namespace kirn::lsp
