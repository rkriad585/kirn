#include "lsp/lsp.h"
#include "ast/ast.h"
#include "driver/driver.h"
#include "support/diag.h"

#include <cctype>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>
#include <map>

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
            if (c == '\\' && p < s.size()) { char e = s[p++]; if (e == 'n') v += '\n'; else if (e == 'r') v += '\r'; else if (e == 't') v += '\t'; else v += e; }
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

void publishDiagnostics(std::ostream& out, const std::string& uri,
                        const std::string& source) {
    kirn::DiagEngine diags;
    kirn::driver::frontEnd(uri, source, diags);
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
                 ",\"source\":\"kirn\",\"message\":" + Json{d.message}.dump() + "}";
    }
    items += "]";
    writeFrame(out, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":" +
               Json{uri}.dump() + ",\"diagnostics\":" + items + "}}");
}

}  // namespace

int runStdio(std::istream& in, std::ostream& out, const std::string& logPath) {
    std::ofstream log;
    if (!logPath.empty()) log.open(logPath, std::ios::app);
    bool shutdown = false;
    std::map<std::string, std::string> open;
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
            reply("{\"capabilities\":{\"textDocumentSync\":{\"openClose\":true,\"change\":2}}}");
        } else if (name == "initialized" || name == "$/cancelRequest") {
            continue;
        } else if (name == "textDocument/didOpen" && params) {
            const Json* doc = params->get("textDocument");
            if (doc) {
                std::string uri = stringValue(doc->get("uri"));
                open[uri] = stringValue(doc->get("text"));
                publishDiagnostics(out, uri, open[uri]);
            }
        } else if (name == "textDocument/didChange" && params) {
            const Json* doc = params->get("textDocument");
            const Json* changes = params->get("contentChanges");
            if (doc && changes && std::holds_alternative<Json::Array>(changes->value)) {
                std::string uri = stringValue(doc->get("uri"));
                const auto& array = std::get<Json::Array>(changes->value);
                if (!array.empty()) open[uri] = stringValue(array.front().get("text"));
                publishDiagnostics(out, uri, open[uri]);
            }
        } else if (name == "textDocument/didClose" && params) {
            const Json* doc = params->get("textDocument");
            std::string uri = doc ? stringValue(doc->get("uri")) : std::string{};
            open.erase(uri);
            writeFrame(out, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":" + Json{uri}.dump() + ",\"diagnostics\":[]}}");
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
