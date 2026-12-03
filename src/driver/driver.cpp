// driver.cpp — the driver core, extracted verbatim from tools/kirn.cpp.
//
// BUILDER-PLAN.md phase 0. This file is the single translation unit of the
// kirn_driver static library. The body below was moved out of tools/kirn.cpp
// unchanged; the only edits are the two wrappers (this header, and the
// namespace close) plus the exposure of the symbols tools/kirn.cpp still needs,
// which a `using` block at the bottom re-exports into kirn::driver.
//
// Why one TU: the original lived inside an unnamed namespace, which has
// internal linkage per translation unit. Keeping it whole preserves linkage
// exactly, so the extraction cannot change behavior. Splitting it later should
// be a deliberate, separately-tested change.
//
// See driver.h for the public surface and src/driver/README.md for the
// extraction map.
#include "driver/driver.h"
#include "driver/payload.h"

#include "ast/ast.h"
#include "backend/native.h"
#include "interp/runtime.h"
#include "lex/lexer.h"
#include "parser/parser.h"
#include "prepro/prepro.h"
#include "hir/hir.h"
#include "mir/mir.h"
#include "mir/borrowck.h"
#include "mir/optimizer.h"
#include "sema/checker.h"
#include "util/tomlmini.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>   // GetEnvironmentVariableA (PATH auto-setup)
#else
// Minimal POSIX shims for the handful of Win32 calls used below (PATH
// auto-setup, app-shim install, and self-path resolution). Keeps the driver
// buildable on Linux dev machines; the Windows-only behaviour (registry
// PATH, .cmd shims, MSVC cl.exe pipeline) is untouched and still gated to
// _WIN32 at the call sites that matter.
#include <unistd.h>
#include <strings.h>
#include <cstring>

#ifndef MAX_PATH
#define MAX_PATH 4096
#endif

static int _stricmp(const char* a, const char* b) { return ::strcasecmp(a, b); }

static char* GetEnvironmentVariableA(const char* name, char* buf, size_t size) {
    const char* v = ::getenv(name);
    if (!v) return nullptr;
    size_t n = ::strlen(v);
    if (n >= size && size) n = size - 1;
    if (size) {
        ::memcpy(buf, v, n);
        buf[n] = 0;
    }
    return buf;
}

static unsigned long GetModuleFileNameA(void*, char* buf, unsigned long size) {
    if (!size) return 0;
    ssize_t n = ::readlink("/proc/self/exe", buf, size - 1);
    if (n < 0) n = 0;
    buf[n] = 0;
    return (unsigned long)n;
}
#endif

namespace fs = std::filesystem;

// The three shared value types are declared in driver.h because they cross the
// library boundary (tools/kirn.cpp constructs a Manifest, passes a BuildOpts).
// The implementation below is at file scope, so alias them in. Types alias
// cleanly; the functions cannot, which is why the public functions are
// forwarders at the bottom instead.
using kirn::driver::BuildOpts;
using kirn::driver::Deps;
using kirn::driver::Manifest;
using kirn::driver::TargetInfo;
using kirn::driver::MirOutcome;

namespace {

using kirn::tomlmini::Doc;

bool readFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF &&
        (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF)
        out.erase(0, 3);   // drop a UTF-8 BOM
    return true;
}

// A small deterministic artifact key for the launcher-only native path. The
// generated launcher is the complete input to this compile, so hashing its
// bytes plus the toolchain/target policy gives a safe cache identity without
// pulling a heavyweight hashing dependency into the driver. Two independent
// 64-bit FNV streams provide a 128-bit printable key and are sufficient for a
// local build cache; cache misses always fall back to the normal compiler.
std::string nativeArtifactKey(const std::string& launcher,
                              const std::string& compiler,
                              const BuildOpts& opts,
                              const std::vector<fs::path>& dependencies) {
    const std::string material = launcher + "\ncompiler=" + compiler +
                                 "\ntarget=" + opts.target +
                                 "\nrelease=" + (opts.release ? "1" : "0") +
                                 "\nstatic=" + (opts.staticLink ? "1" : "0") +
                                 "\nforeign-libs=" + [&] { std::string s; for (const auto& v : opts.foreignLibs) s += v + ";"; return s; }() +
                                 "\nforeign-flags=" + [&] { std::string s; for (const auto& v : opts.foreignLinkFlags) s += v + ";"; return s; }() +
                                 "\nforeign-includes=" + [&] { std::string s; for (const auto& v : opts.foreignIncludeDirs) s += v + ";"; return s; }() +
                                 "\ncache-format=3";
    std::ostringstream dependencyMaterial;
    dependencyMaterial << material;
    for (const auto& dependency : dependencies) {
        std::error_code ec;
        const auto size = fs::file_size(dependency, ec);
        const auto stamp = fs::last_write_time(dependency, ec).time_since_epoch().count();
        dependencyMaterial << "\nlib=" << dependency.generic_string()
                           // libc++ on Apple represents filesystem clock reps
                           // as __int128; normalize before streaming so the
                           // cache key is portable across standard libraries.
                           << ":" << (ec ? 0 : size) << ":"
                           << (ec ? 0 : static_cast<std::intmax_t>(stamp));
    }
    const std::string keyMaterial = dependencyMaterial.str();
    uint64_t a = 1469598103934665603ull;
    uint64_t b = 1099511628211ull ^ 0x9e3779b97f4a7c15ull;
    for (unsigned char c : keyMaterial) {
        a ^= c; a *= 1099511628211ull;
        b ^= (uint64_t)c + 0x9d; b *= 14029467366897019727ull;
        b ^= a >> 29;
    }
    std::ostringstream key;
    key << std::hex << a << b;
    return key.str();
}

fs::path nativeArtifactCachePath(const std::string& key) {
    const char* explicitDir = std::getenv("KIRN_CACHE");
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    fs::path root;
    if (explicitDir && *explicitDir) root = explicitDir;
    else if (xdg && *xdg) root = fs::path(xdg) / "kirn";
    else return {};
    return root / "native" / key;
}

bool writeFile(const fs::path& path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out << content;
    return out.good();
}

std::string trimSlashes(std::string s) {
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    return s;
}

std::string lastSegment(const std::string& p) {
    size_t cut = p.find_last_of("/\\");
    return cut == std::string::npos ? p : p.substr(cut + 1);
}

// null device for shell probes: `nul` only means that on Windows.
const char* shellNullDevice() {
#ifdef _WIN32
    return "nul";
#else
    return "/dev/null";
#endif
}

std::string todayIso() {
    time_t t = time(nullptr);
    tm tmv{};
#ifdef _WIN32
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    return buf;
}

// ---------------------------------------------------------------------------
// manifests: kirn.toml
// ---------------------------------------------------------------------------


Manifest readManifest(const fs::path& dir) {
    Manifest m;
    std::string text;
    if (!readFile((dir / "kirn.toml").string(), text)) {
        return m;
    }
    Doc d = kirn::tomlmini::parse(text);
    m.name = kirn::tomlmini::get(d, "package", "name");
    m.version = kirn::tomlmini::get(d, "package", "version", "0.0.1-b3");
    m.type = kirn::tomlmini::get(d, "package", "type", "app");
    m.main = kirn::tomlmini::get(d, "package", "main");
    m.docs = kirn::tomlmini::get(d, "package", "docs", "docs/index.md");
    m.description = kirn::tomlmini::get(d, "package", "description");
    m.license = kirn::tomlmini::get(d, "package", "license");
    m.author = kirn::tomlmini::get(d, "package", "author");
    m.repo = kirn::tomlmini::get(d, "package", "repo");
    m.readme = kirn::tomlmini::get(d, "package", "readme", "README.md");
    m.homepage = kirn::tomlmini::get(d, "package", "homepage");
    m.gitignore = kirn::tomlmini::get(d, "git", "gitignore", "true") != "false";
    m.gitkeep = kirn::tomlmini::get(d, "git", "gitkeep", "false") == "true";
    {
        std::string extra = kirn::tomlmini::get(d, "git", "ignore", "");
        size_t a = extra.find('[');
        size_t b = extra.rfind(']');
        if (a != std::string::npos && b != std::string::npos) {
            std::string body = extra.substr(a + 1, b - a - 1), cur;
            bool q = false;
            for (char c : body) {
                if (c == '"') q = !q;
                if (c == ',' && !q) { m.gitIgnoreExtra.push_back(kirn::tomlmini::strip(cur)); cur.clear(); }
                else cur += c;
            }
            m.gitIgnoreExtra.push_back(kirn::tomlmini::strip(cur));
        }
    }
    for (const auto& [k, v] : d.kv) {
        if (k.rfind("package.authors", 0) == 0 ||
            k.rfind("package.tags", 0) == 0 ||
            k.rfind("package.keywords", 0) == 0) {
            // inline arrays ["a", "b"]
            size_t a = v.find('['), b = v.rfind(']');
            if (a == std::string::npos || b == std::string::npos) continue;
            std::string body = v.substr(a + 1, b - a - 1);
            std::string cur;
            bool q = false;
            std::vector<std::string> items;
            for (char c : body) {
                if (c == '"') q = !q;
                if (c == ',' && !q) {
                    items.push_back(cur);
                    cur.clear();
                } else
                    cur += c;
            }
            items.push_back(cur);
            for (auto& it : items) {
                std::string s = kirn::tomlmini::strip(it);
                if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
                    s = s.substr(1, s.size() - 2);
                if (!s.empty())
                    (k.rfind("package.tags", 0) == 0 ? m.tags
                     : k.rfind("package.keywords", 0) == 0 ? m.keywords
                                                           : m.authors)
                        .push_back(s);
            }
        }
    }
    for (const auto& [name, spec] : kirn::tomlmini::dependencies(d)) {
        Deps::mapped_type e;
        for (const auto& [ik, iv] : spec) e[ik] = kirn::tomlmini::unquote(iv);
        m.deps[name] = e;
    }
    for (const auto& [key, value] : d.kv) {
        if (key.rfind("features.", 0) == 0) {
            std::string raw = value;
            size_t a = raw.find('['), b = raw.rfind(']');
            if (a == std::string::npos || b == std::string::npos || b <= a) continue;
            std::string body = raw.substr(a + 1, b - a - 1), cur;
            bool quoted = false;
            std::vector<std::string> values;
            for (char c : body) {
                if (c == '"') quoted = !quoted;
                if (c == ',' && !quoted) {
                    std::string item = kirn::tomlmini::strip(cur);
                    if (!item.empty()) values.push_back(kirn::tomlmini::unquote(item));
                    cur.clear();
                } else cur += c;
            }
            std::string item = kirn::tomlmini::strip(cur);
            if (!item.empty()) values.push_back(kirn::tomlmini::unquote(item));
            m.features[key.substr(9)] = std::move(values);
        } else if (key.rfind("entry_points.", 0) == 0) {
            m.entryPoints[key.substr(13)] = kirn::tomlmini::unquote(value);
        }
    }
    for (const auto& [key, value] : d.kv) {
        const std::string prefix = "foreign.";
        if (key.rfind(prefix, 0) == 0)
            m.foreign[key.substr(prefix.size())] = kirn::tomlmini::unquote(value);
    }
    return m;
}

std::string tomlArray(const std::vector<std::string>& v) {
    if (v.empty()) return "[]";
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i)
        o += (i ? ", " : "") + kirn::tomlmini::quote(v[i]);
    return o + "]";
}

void writeManifest(const fs::path& dir, const Manifest& m) {
    std::ostringstream o;
    o << "[package]\n";
    o << "name = " << kirn::tomlmini::quote(m.name) << "\n";
    o << "version = " << kirn::tomlmini::quote(m.version) << "\n";
    o << "type = " << kirn::tomlmini::quote(m.type) << "\n";
    if (!m.main.empty()) o << "main = " << kirn::tomlmini::quote(m.main) << "\n";
    if (!m.docs.empty()) o << "docs = " << kirn::tomlmini::quote(m.docs) << "\n";
    if (!m.description.empty())
        o << "description = " << kirn::tomlmini::quote(m.description) << "\n";
    if (!m.license.empty())
        o << "license = " << kirn::tomlmini::quote(m.license) << "\n";
    if (!m.author.empty())
        o << "author = " << kirn::tomlmini::quote(m.author) << "\n";
    if (!m.authors.empty()) o << "authors = " << tomlArray(m.authors) << "\n";
    if (!m.repo.empty()) o << "repo = " << kirn::tomlmini::quote(m.repo) << "\n";
    if (!m.homepage.empty())
        o << "homepage = " << kirn::tomlmini::quote(m.homepage) << "\n";
    if (!m.readme.empty() && m.readme != "README.md")
        o << "readme = " << kirn::tomlmini::quote(m.readme) << "\n";
    if (!m.tags.empty()) o << "tags = " << tomlArray(m.tags) << "\n";
    if (!m.keywords.empty())
        o << "keywords = " << tomlArray(m.keywords) << "\n";
    if (!m.features.empty()) {
        o << "\n[features]\n";
        for (const auto& [name, values] : m.features)
            o << name << " = " << tomlArray(values) << "\n";
    }
    if (!m.entryPoints.empty()) {
        o << "\n[entry_points]\n";
        for (const auto& [name, path] : m.entryPoints)
            o << name << " = " << kirn::tomlmini::quote(path) << "\n";
    }
    if (!m.gitignore || m.gitkeep || !m.gitIgnoreExtra.empty()) {
        o << "\n[git]\n";
        if (!m.gitignore) o << "gitignore = false\n";
        if (m.gitkeep) o << "gitkeep = true\n";
        if (!m.gitIgnoreExtra.empty())
            o << "ignore = " << tomlArray(m.gitIgnoreExtra) << "\n";
    }
    o << "\n[dependencies]\n";
    for (const auto& [name, spec] : m.deps) {
        if (spec.size() == 1 && spec.count("version"))
            o << name << " = " << kirn::tomlmini::quote(spec.at("version"))
              << "\n";
        else {
            o << name << " = { ";
            bool first = true;
            for (const auto& [ik, iv] : spec) {
                if (!first) o << ", ";
                first = false;
                o << ik << " = " << kirn::tomlmini::quote(iv);
            }
            o << " }\n";
        }
    }
    if (!m.foreign.empty()) {
        o << "\n[foreign]\n";
        for (const auto& [key, value] : m.foreign)
            o << key << " = " << kirn::tomlmini::quote(value) << "\n";
    }
    writeFile(dir / "kirn.toml", o.str());
}

// ---------------------------------------------------------------------------
// lockfile: kirn.lock — pins exactly what is installed where
// ---------------------------------------------------------------------------

struct LockEntry {
    std::string name, source, url, tag, commit, version, installed;
};

std::vector<LockEntry> readLock(const fs::path& dir) {
    std::vector<LockEntry> out;
    std::string text;
    if (!readFile((dir / "kirn.lock").string(), text)) return out;
    Doc d = kirn::tomlmini::parse(text);
    for (const auto& t : d.tables) {
        if (t.name != "lock") continue;
        LockEntry e;
        auto g = [&](const char* k) {
            auto it = t.kv.find(k);
            return it == t.kv.end() ? "" : kirn::tomlmini::unquote(it->second);
        };
        e.name = g("name");
        e.source = g("source");
        e.url = g("url");
        e.tag = g("tag");
        e.commit = g("commit");
        e.version = g("version");
        e.installed = g("installed");
        if (!e.name.empty()) out.push_back(e);
    }
    return out;
}

void writeLock(const fs::path& dir, const std::vector<LockEntry>& locks) {
    std::ostringstream o;
    o << "# kirn.lock - generated by `kirn install/update`. Commit this file.\n";
    for (const auto& e : locks) {
        o << "\n[[lock]]\n";
        o << "name = " << kirn::tomlmini::quote(e.name) << "\n";
        o << "source = " << kirn::tomlmini::quote(e.source) << "\n";
        o << "url = " << kirn::tomlmini::quote(e.url) << "\n";
        o << "tag = " << kirn::tomlmini::quote(e.tag) << "\n";
        o << "commit = " << kirn::tomlmini::quote(e.commit) << "\n";
        o << "version = " << kirn::tomlmini::quote(e.version) << "\n";
        o << "installed = " << kirn::tomlmini::quote(e.installed) << "\n";
    }
    writeFile(dir / "kirn.lock", o.str());
}

bool copyTree(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    // refuse to copy a tree into itself (case-insensitive on win32)
    std::string f = fs::weakly_canonical(from, ec).string();
    std::string t = fs::weakly_canonical(to, ec).string();
    for (char& c : f) c = (char)tolower((unsigned char)c);
    for (char& c : t) c = (char)tolower((unsigned char)c);
    if (t.rfind(f + "/", 0) == 0 || t.rfind(f + "\\", 0) == 0 || t == f) {
        std::cerr << "kirn install: destination lies inside the source\n";
        return false;
    }
    fs::create_directories(to, ec);
    if (ec) {
        std::cerr << "kirn install: mkdir " << to.string() << ": "
                  << ec.message() << "\n";
        return false;
    }
    for (fs::directory_iterator it(from, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (ec) break;
        const fs::path& p = it->path();
        if (p.filename() == ".git") continue;   // never ship VCS metadata
        if (it->is_directory(ec)) {
            if (!copyTree(p, to / p.filename())) return false;
        } else if (it->is_regular_file(ec)) {
            fs::copy_file(p, to / p.filename(), fs::copy_options::overwrite_existing,
                          ec);
            if (ec) {
                std::cerr << "kirn install: copy " << p.string() << ": "
                          << ec.message() << "\n";
                return false;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// module/library search paths
// ---------------------------------------------------------------------------

// Convention-file resolution for a project root (used by `run` and `build`):
//   kirn.toml [package] main -> code/main.kn -> main.kn -> code/pin.kn -> pin.kn
// Returns the relative path to the chosen entry, or "" when none exists.
std::string resolveEntry(const Manifest& m, const fs::path& dir) {
    std::string probe;
    if (!m.main.empty() && fs::is_regular_file(dir / m.main)) return m.main;
    const char* cands[] = {"code/main.kn", "main.kn", "code/pin.kn",
                           "pin.kn"};
    for (const char* c : cands)
        if (fs::is_regular_file(dir / c)) return c;
    return "";
}

// globally installed packages (importable)
std::string globalPkgDir() {
    const char* home = std::getenv("USERPROFILE");
    if (!home) home = std::getenv("HOME");
    return home ? std::string(home) + "/.kirn/pats" : "";
}

// app shims live under ~/.kirn/apps/bin for global installs (kept out of
// the pats tree so /bin stays importable); local shims stay in ./pats/bin.
std::string globalAppsBinDir() {
    const char* home = std::getenv("USERPROFILE");
    if (!home) home = std::getenv("HOME");
    return home ? std::string(home) + "/.kirn/apps/bin" : "";
}

// Defined with the other executable/root helpers below; the shared resolver
// needs it here so installed binaries can discover <prefix>/stdlib.
std::string selfExeDir();
std::string resourceRoot();

std::vector<std::string> libDirsFor(const std::string& script) {
    std::vector<std::string> dirs;
    // An explicit standard-library override is the highest-precedence root.
    // This is the installed-tree equivalent of rustup's sysroot override: a
    // project must not accidentally select a checkout-local stdlib when the
    // user explicitly selected another one.
    if (const char* env = std::getenv("KIRN_STDLIB")) dirs.push_back(env);
    if (const char* env = std::getenv("KIRN_PATS")) dirs.push_back(env);
    // The `script` is either a directory (project root) or a file path whose
    // parent is the project root. Resolve robustly regardless of trailing
    // slashes / relative prefixes like "./proj".
    //
    // A bare filename ("main.kn", no directory component) has an EMPTY
    // parent_path(). Using that as `dir` builds "/pats", "/../stdlib" and
    // "/../../stdlib" -- absolute paths off the filesystem root, so the
    // sibling module next to the entry file is never found and the program
    // panics with `unknown module`. An empty parent means "the CWD", so map
    // it to "."; that is also what `kirn run` already passes explicitly.
    fs::path sp(script);
    std::string dir;
    if (script.empty() || script == ".") {
        dir = ".";
    } else if (fs::is_directory(sp)) {
        dir = script;
    } else {
        std::string parent = sp.parent_path().string();
        dir = parent.empty() ? "." : parent;
    }
    // package root: everything lands under <base>/pats (managed pats share the
    // root with ad-hoc modules); apps additionally get a <base>/pats/bin binary.
    dirs.push_back(dir + "/pats");
    if (!globalPkgDir().empty()) {
        dirs.push_back(globalPkgDir());
    }
    dirs.push_back(dir + "/../stdlib");
    dirs.push_back(dir + "/../../stdlib");
    // Installed releases place both executables in <prefix>/bin and stdlib at
    // <prefix>/stdlib.  Source-tree builds have the same shape at
    // <checkout>/build and <checkout>/stdlib.  Resolve both without requiring
    // KIRN_STDLIB, while retaining the explicit override above as first choice.
    dirs.push_back((fs::path(resourceRoot()) / "stdlib").generic_string());
    dirs.push_back(dir);   // a project/package can import itself
    return dirs;
}

// install destination: <base>/<name> for every package; apps additionally get
// a shim (see appsBinDir). Project base = ./pats, global = ~/.kirn/pats
// (relative .kirn/pats fallback when $HOME/$USERPROFILE is unset).
fs::path pkgBase(bool global_) {
    if (global_) {
        std::string g = globalPkgDir();
        return g.empty() ? fs::path(".kirn/pats") : fs::path(g);
    }
    return fs::path("pats");
}

// app binary directory: local ./pats/bin, global ~/.kirn/apps/bin
fs::path appsBinDir(bool global_) {
    if (global_) {
        std::string b = globalAppsBinDir();
        return b.empty() ? fs::path(".kirn/apps/bin") : fs::path(b);
    }
    return pkgBase(false) / "bin";
}

// append dir to the USER Path (registry-backed; survives new shells).
bool ensureUserPathContains(const std::string& dirRaw) {
    std::string dir = dirRaw;
    std::replace(dir.begin(), dir.end(), '/', '\\');
    char buf[32767];
    size_t n = 0;
    if (GetEnvironmentVariableA("PATH", buf, sizeof(buf)))
        for (const char* s = buf; *s;) {
            std::string part;
            while (*s && *s != ';') part += *s++;
            if (_stricmp(part.c_str(), dir.c_str()) == 0) return true;
            if (*s) ++s;
        }
    (void)n;
    std::string ps =
        "powershell -NoProfile -Command \"$p=[Environment]::"
        "GetEnvironmentVariable('Path','User'); if($p -notlike '*"
        + dir +
        "*'){[Environment]::SetEnvironmentVariable('Path', $p.TrimEnd(';')+';"
        + dir + "','User')}\"";
    return std::system(ps.c_str()) == 0;
}

// ---------------------------------------------------------------------------
// compile pipeline shared by run/test/build
// ---------------------------------------------------------------------------

// Defined below; declared here because the 3-argument form forwards to it.
std::vector<kirn::ast::StmtP> frontEnd(
    const std::string& path, const std::string& src, kirn::DiagEngine& diags,
    std::unique_ptr<kirn::sema::Checker>& chkOut,
    const std::vector<kirn::prepro::CommandLineDefine>& defines);

// check one source; returns program or empty vector on error (diags printed)
std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
                                       const std::string& src,
                                       kirn::DiagEngine& diags) {
    std::unique_ptr<kirn::sema::Checker> chk;
    return frontEnd(path, src, diags, chk, {});
}

std::vector<kirn::ast::StmtP> frontEnd(
    const std::string& path, const std::string& src, kirn::DiagEngine& diags,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    std::unique_ptr<kirn::sema::Checker> chk;
    return frontEnd(path, src, diags, chk, defines);
}

std::vector<kirn::ast::StmtP> frontEnd(
    const std::string& path, const std::string& src, kirn::DiagEngine& diags,
    const kirn::sema::LintConfig& lint,
    const kirn::sema::CheckerSetup& setup,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    auto toks = kirn::Lexer(src, path, diags).lexAll();
    if (diags.errorCount()) return {};
    kirn::prepro::Preprocessor pp(path, diags);
    kirn::prepro::applyCommandLineDefines(pp, defines);
    toks = pp.run(std::move(toks));
    if (diags.errorCount()) return {};
    auto body = kirn::Parser(toks, diags).parseProgram();
    if (diags.errorCount()) return {};
    kirn::sema::Checker chk(diags, &lint);
    if (setup) setup(chk);
    chk.checkModule(body);
    return body;
}

std::vector<kirn::ast::StmtP> frontEnd(
    const std::string& path, const std::string& src, kirn::DiagEngine& diags,
    const kirn::sema::LintConfig& lint,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return frontEnd(path, src, diags, lint, kirn::sema::CheckerSetup{}, defines);
}

// Same pipeline, but hands back the Checker.
//
// The Checker was previously a local that died with the function, so anything
// downstream of type checking had to re-lex and re-parse to get one -- the
// --native path does exactly that (and now does not), and HIR needs the
// resolved types. Keeping the AST and the thing that typed it together is the
// whole point; a second pass risks a second opinion.
std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
                                       const std::string& src,
                                       kirn::DiagEngine& diags,
                                       std::unique_ptr<kirn::sema::Checker>& chkOut,
                                       const kirn::sema::CheckerSetup& setup,
                                       const std::vector<kirn::prepro::CommandLineDefine>&
                                           defines) {
    auto toks = kirn::Lexer(src, path, diags).lexAll();
    if (diags.errorCount()) return {};
    // Preprocess between lex and parse (phase 2). Placed here rather than in the
    // callers so that `kirn run`, `kirn test` and `kirn build` all see the same
    // expansion, and so that a file with no directives is provably unaffected:
    // scanDirectives finds nothing and expand() copies the stream through.
    kirn::prepro::Preprocessor pp(path, diags);
    kirn::prepro::applyCommandLineDefines(pp, defines);
    toks = pp.run(std::move(toks));
    if (diags.errorCount()) return {};
    auto body = kirn::Parser(toks, diags).parseProgram();
    if (diags.errorCount()) return {};
    chkOut = std::make_unique<kirn::sema::Checker>(diags);
    if (setup) setup(*chkOut);
    chkOut->checkModule(body);
    return body;
}

std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
                                       const std::string& src,
                                       kirn::DiagEngine& diags,
                                       std::unique_ptr<kirn::sema::Checker>& chkOut,
                                       const std::vector<kirn::prepro::CommandLineDefine>&
                                           defines) {
    return frontEnd(path, src, diags, chkOut, kirn::sema::CheckerSetup{}, defines);
}

void printDiags(const std::string& path, const kirn::DiagEngine& diags) {
    for (const auto& d : diags.diags())
        if (d.sev == kirn::Sev::Error || d.sev == kirn::Sev::InternalError)
            std::cerr << path << ":" << d.line << ":" << d.col
                      << ": error: " << d.message << "\n";
    for (const auto& d : diags.diags())
        if (d.sev == kirn::Sev::Warning || d.sev == kirn::Sev::Note)
            std::cerr << path << ":" << d.line << ":" << d.col
                      << ": warning[" << d.code << "]: " << d.message << "\n";
}

int runProgramSrc(const std::string& label, const std::string& src,
                  const std::vector<std::string>& dirs,
                  const std::map<std::string, std::string>& embedded,
                  const std::vector<std::string>& progArgs,
                  bool gc,
                  bool testMode,
                  const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    kirn::DiagEngine diags;
    auto body = frontEnd(label, src, diags, defines);
    if (diags.errorCount()) {
        printDiags(label, diags);
        return 65;
    }
    if (diags.warningCount()) printDiags(label, diags);
    kirn::ast::Stmt root;
    root.kind = kirn::ast::StKind::Pass;
    root.body = std::move(body);
    try {
        kirn::interp::Interpreter interp(root);
        if (gc) interp.enableGc();
        for (const auto& d : dirs) interp.addStdlibDir(d);
        for (const auto& [name, esrc] : embedded)
            interp.addEmbeddedSource(name, esrc);
        for (const auto& [kind, spec] : defines)
            interp.addPreprocessorDefine(kind, spec);
        interp.setProgramArgs(progArgs);
        interp.enableVm();   // bytecode VM is the default runner
        kirn::interp::Value r = interp.run(testMode);
        return r.k == kirn::interp::VK::Int ? (int)r.i : 0;
    } catch (const kirn::interp::PanicSignal& p) {
        fflush(stdout);
        fputs(("panic: " + p.msg + "\n").c_str(), stderr);
        return 70;
    } catch (const kirn::interp::SignalRaise&) {
        fflush(stdout);
        fputs("panic: uncaught raise escaped main\n", stderr);
        return 70;
    } catch (std::exception& ex) {
        std::cerr << "internal error: " << ex.what() << "\n";
        return 70;
    }
}

// ---- stage-oracle verbs: lex / parse / check -------------------------------
// Phase 1 extracts the three stage drivers out of their own main()s so
// `kirnc lex|parse|check` and the legacy `kirnlex|kirnparse|kirncheck`
// binaries run the SAME code. Keeping one implementation is the entire point:
// the plan's verify criterion is that the two produce byte-identical output, and
// a criterion you can only meet by having one implementation is a criterion you
// cannot silently break later.
//
// `toolName` is the invoked name, threaded in rather than read from argv[0], so
// the old binaries keep printing "kirncheck: cannot open ..." and
// "usage: kirnlex ...". Reading argv[0] inside the library would make
// `kirnc check` claim to be "kirnc", which is a different contract.

// Read a source file WITHOUT the BOM strip that readFile() above performs.
//
// This is not an oversight. 7 files in tests/negative/ start with a UTF-8 BOM,
// and renderDiags echoes the offending source line verbatim, so the recorded
// golden output for those files contains the BOM bytes. Stripping it here would
// render " 1 | ;" where the golden says " 1 | <BOM>;". The lexer skips a BOM
// itself, so token positions are unaffected either way; only the echoed line
// differs, and that is what the golden pins.
bool readSourceVerbatim(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

bool splitCommandLineDefines(
    const std::vector<std::string>& args,
    std::vector<std::string>& rest,
    std::vector<kirn::prepro::CommandLineDefine>& defines,
    std::string& error) {
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a != "-D" && a != "-U" && a.rfind("-D", 0) != 0 &&
            a.rfind("-U", 0) != 0) {
            rest.push_back(a);
            continue;
        }
        const char kind = a[1];
        std::string spec = a.size() > 2 ? a.substr(2) : "";
        if (spec.empty()) {
            if (i + 1 >= args.size() || args[i + 1].empty() ||
                args[i + 1][0] == '-') {
                error = a + " requires an argument";
                return false;
            }
            spec = args[++i];
        }
        if (kind == 'U' && spec.find('=') != std::string::npos) {
            error = a + " does not accept a value";
            return false;
        }
        defines.emplace_back(kind, std::move(spec));
    }
    return true;
}

int cmdLex(const std::vector<std::string>& args, const char* toolName) {
    bool dump = false;
    std::vector<fs::path> paths;
    for (const auto& a : args) {
        if (a == "--dump") dump = true;
        else paths.push_back(a);
    }
    if (paths.empty()) {
        std::cerr << "usage: " << toolName << " [--dump] <file.kn | dir>...\n";
        return 2;
    }

    // collect() + sort are part of the observable contract: the file order is
    // the "N/M files clean" denominator and the summary's ordering.
    std::vector<fs::path> files;
    for (const auto& p : paths) {
        if (fs::is_directory(p)) {
            std::error_code ec;
            for (auto& e : fs::recursive_directory_iterator(p, ec)) {
                if (ec) break;
                if (e.is_regular_file() && e.path().extension() == ".kn")
                    files.push_back(e.path());
            }
        } else {
            files.push_back(p);
        }
    }
    std::sort(files.begin(), files.end());

    size_t totalErrors = 0, okFiles = 0;
    for (const auto& f : files) {
        std::string src;
        if (!readSourceVerbatim(f.string(), src)) {
            std::cerr << f.string() << ": cannot read file\n";
            ++totalErrors;
            continue;
        }

        kirn::DiagEngine diags;
        kirn::Lexer lexer(src, f.string(), diags);
        std::vector<kirn::Token> toks = lexer.lexAll();

        // Only for a single file: a directory walk would interleave dumps.
        if (dump && files.size() == 1) {
            for (const auto& t : toks)
                std::cout << kirn::tokName(t.kind) << '\t' << t.line << ':'
                          << t.col << '\t' << t.text << '\n';
        }

        if (diags.ok()) {
            ++okFiles;
            // toks.size() - 1: the trailing Eof token is printed but not counted.
            std::cout << f.string() << ": OK (" << (toks.size() - 1)
                      << " tokens)\n";
        } else {
            for (const auto& d : diags.diags())
                std::cout << f.string() << ':' << d.line << ':' << d.col
                          << ": error: " << d.message << '\n';
            totalErrors += diags.count();
        }
    }

    std::cout << "---\n" << okFiles << "/" << files.size()
              << " files clean, " << totalErrors << " diagnostic(s)\n";
    return totalErrors ? 1 : 0;
}

int cmdParse(const std::vector<std::string>& args, const char* toolName) {
    bool wantAst = false;
    std::string file;
    std::vector<std::string> cleanArgs;
    std::vector<kirn::prepro::CommandLineDefine> defines;
    std::string defineError;
    if (!splitCommandLineDefines(args, cleanArgs, defines, defineError)) {
        std::cerr << toolName << ": " << defineError << "\n";
        return 2;
    }
    for (const auto& a : cleanArgs) {
        if (a == "--ast") wantAst = true;
        else if (a == "-h" || a == "--help") {
            std::cout << "usage: " << toolName << " [--ast] <file.kn>\n";
            return 0;
        } else file = a;   // last non-flag wins, as the original did
    }
    if (file.empty()) {
        std::cerr << "usage: " << toolName << " [--ast] <file.kn>\n";
        return 2;
    }

    std::string src;
    if (!readSourceVerbatim(file, src)) {
        std::cerr << toolName << ": cannot open '" << file << "'\n";
        return 2;
    }

    kirn::DiagEngine diags;
    auto toks = kirn::Lexer(src, file, diags).lexAll();

    size_t lexErrors = diags.count();
    size_t parseErrors = 0;
    if (lexErrors == 0) {
        // Preprocess before parsing, exactly as frontEnd does. Without this the
        // directive tokens reached the parser and it reported
        // "expected expression, found '.'" on the {.fn.} line.
        kirn::prepro::Preprocessor pp(file, diags);
        kirn::prepro::applyCommandLineDefines(pp, defines);
        toks = pp.run(std::move(toks));
        lexErrors = diags.count();
    }
    if (lexErrors == 0) {
        auto prog = kirn::Parser(toks, diags).parseProgram();
        parseErrors = diags.count() - lexErrors;
        // The partial AST is dumped even when the parse failed, and it is
        // dumped BEFORE the diagnostics. Both are pinned by the goldens.
        if (wantAst)
            for (const auto& st : prog) kirn::ast::dump(*st);
        if (parseErrors == 0)
            std::cout << file << ": OK (" << prog.size()
                      << " top-level statements)\n";
    }

    for (const auto& d : diags.diags())
        std::cout << file << ":" << d.line << ":" << d.col << ": error: "
                  << d.message << "\n";
    size_t total = diags.count();
    if (total == 0) return 0;
    std::cout << file << ": " << total << " error(s) (" << lexErrors
              << " lex, " << parseErrors << " parse)\n";
    return 1;
}

int cmdCheck(const std::vector<std::string>& args, const char* toolName) {
    std::string file;
    bool color = false;
    bool plain = false;
    bool strict = false;
    std::vector<std::string> cleanArgs;
    std::vector<kirn::prepro::CommandLineDefine> defines;
    std::string defineError;
    if (!splitCommandLineDefines(args, cleanArgs, defines, defineError)) {
        std::cerr << toolName << ": " << defineError << "\n";
        return 2;
    }
    for (const auto& a : cleanArgs) {
        if (a == "-h" || a == "--help") {
            std::cout << "usage: " << toolName
                      << " [--color|--no-color|--plain] [--strict] <file.kn>\n";
            return 0;
        }
        if (a == "--color") { color = true; continue; }
        if (a == "--no-color") { color = false; continue; }
        if (a == "--plain") { plain = true; continue; }
        if (a == "--strict") { strict = true; continue; }
        file = a;
    }
    if (file.empty()) {
        std::cerr << "usage: " << toolName << " <file.kn>\n";
        return 2;
    }

    std::string src;
    if (!readSourceVerbatim(file, src)) {
        std::cerr << toolName << ": cannot open '" << file << "'\n";
        return 2;
    }

    // Staged, so a lex or parse error never reaches the checker. This is NOT
    // frontEnd(): that collapses the stages and prints nothing, so it cannot
    // produce the "(L lex, P parse)" split or the caret block below.
    kirn::DiagEngine diags;
    auto toks = kirn::Lexer(src, file, diags).lexAll();
    size_t front = diags.count();
    if (front == 0) {
        // Same seam as frontEnd: preprocess, then parse. A macro must be
        // invisible to `kirnc check` exactly as it is to `kirn run`; if the two
        // disagree, a program that runs is a program `check` rejects.
        kirn::prepro::Preprocessor pp(file, diags);
        kirn::prepro::applyCommandLineDefines(pp, defines);
        toks = pp.run(std::move(toks));
        front = diags.count();
    }
        if (front == 0) {
            auto prog = kirn::Parser(toks, diags).parseProgram();
            front = diags.count();
            if (front == 0) {
                kirn::sema::Checker checker(diags);
                checker.setStrict(strict);
                checker.checkModule(prog);
                strict = strict || checker.strictRequested();

                // `--strict` is a user-facing safety mode, not merely an MIR
                // dump option.  Run the same verified HIR -> MIR -> borrowck
                // pipeline used by `kirnc rt --strict`, but keep diagnostics
                // in this check's SourceMap/rendering path so the user gets
                // normal error codes, carets, and secondary origin notes.
                if (strict && diags.errorCount() == 0) {
                    kirn::hir::Context ctx;
                    auto hm = kirn::hir::lower(
                        prog, checker, ctx, diags, kirn::hir::LowerOptions{});
                    if (diags.errorCount() == 0) {
                        auto hv = kirn::hir::verify(hm, ctx);
                        if (!hv.empty()) {
                            for (const auto& v : hv)
                                diags.error(kirn::SpanRange::point(v.span.line, v.span.col))
                                    .code("E-HIR")
                                    .msg(v.message)
                                    .emit();
                        } else {
                            auto mp = kirn::mir::build(
                                hm, ctx, kirn::mir::BuildOptions{});
                            auto mv = kirn::mir::verify(mp);
                            if (!mv.empty()) {
                                for (const auto& v : mv)
                                    diags.error(kirn::SpanRange::point(v.span.line, v.span.col))
                                        .code("E-MIR")
                                        .msg(v.message)
                                        .emit();
                            } else {
                                for (const auto& v : kirn::mir::borrowCheck(mp)) {
                                    auto b = diags.error(
                                        kirn::SpanRange::point(v.span.line, v.span.col))
                                        .code("E-BORROW")
                                        .msg(v.message);
                                    for (const auto& n : v.notes)
                                        b.note(kirn::SpanRange::point(n.span.line, n.span.col),
                                               n.message);
                                    b.emit();
                                }
                            }
                        }
                    }
                }
            }
        }

    if (diags.count()) {
        kirn::SourceMap sm(src);
        std::string out;
        // stdout, and renderDiags -- NOT printDiags, which goes to stderr with
        // a different one-line format.
        kirn::renderDiags(file, sm, diags.diags(), color, plain, out);
        std::cout << out;
        std::cout << file << ": " << diags.errorCount() << " error(s)";
        if (diags.warningCount())
            std::cout << ", " << diags.warningCount() << " warning(s)";
        std::cout << "\n";
        // Warnings alone are not a failure. errorCount() counts only
        // Sev::Error, so an InternalError would slip through as success.
        return diags.errorCount() ? 1 : 0;
    }
    std::cout << file << ": OK\n";
    return 0;
}

// --- -E: preprocess only ---------------------------------------------------
//
// The stop-at-stage dump. Deliberately the same shape as cmdLex's --dump -- one
// `KIND\tline:col\ttext` line per token -- rather than reconstructed source
// text, for two reasons that the research settled rather than taste:
// gcc/clang print text, but rustc's text output is documented as lossy in a way
// that matters (expanded code can parse fine and compute a different answer),
// and this project's verification strategy is byte-exact goldens, which text
// spacing cannot support. Reusing the existing format also means the `-E` and
// `lex` goldens are directly comparable and the lexer dump stays the one
// documented token format.
int cmdPreprocess(const std::vector<std::string>& args, const char* toolName) {
    std::string file;
    bool haveFile = false;
    // -D/-U are collected in order and applied in order, so a later -U can undo
    // an earlier -D. gcc processes them left to right for the same reason.
    std::vector<std::pair<char, std::string>> defines;  // 'D' or 'U'
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            std::cout << "usage: " << toolName
                      << " [-D name[=value]] [-U name] <file.kn>\n"
                      << "  preprocess only; print the expanded token stream\n";
            return 0;
        }
        if (a.rfind("-D", 0) == 0 || a.rfind("-U", 0) == 0) {
            const char kind = a[1];
            std::string rest = a.substr(2);
            // Both the joined (-DNAME=V) and the separated (-D NAME=V) gcc
            // spellings are accepted. Supporting only one of them is a trap:
            // the other is silently treated as a filename.
            if (rest.empty()) {
                if (i + 1 >= args.size()) {
                    std::cerr << toolName << ": " << a << " requires an argument\n";
                    return 2;
                }
                rest = args[++i];
            }
            if (rest.rfind("-", 0) == 0) {
                std::cerr << toolName << ": " << a << " requires an argument\n";
                return 2;
            }
            defines.emplace_back(kind, rest);
            continue;
        }
        // Anything else is the input. Last one wins, matching cmdParse/cmdCheck
        // so the three stage verbs share one argument convention.
        file = a;
        haveFile = true;
    }
    if (!haveFile) {
        std::cerr << "usage: " << toolName
                  << " [-D name[=value]] [-U name] <file.kn>\n";
        return 2;
    }

    std::string src;
    if (!readSourceVerbatim(file, src)) {
        std::cerr << toolName << ": cannot open '" << file << "'\n";
        return 2;
    }

    kirn::DiagEngine diags;
    auto toks = kirn::Lexer(src, file, diags).lexAll();
    if (diags.errorCount()) {
        for (const auto& d : diags.diags())
            std::cout << file << ':' << d.line << ':' << d.col << ": error: "
                      << d.message << '\n';
        std::cout << file << ": " << diags.count() << " error(s) (lex)\n";
        return 1;
    }

    // The filename is threaded in explicitly: Token carries no file id, so
    // __FILE__ cannot come from the stream.
    kirn::prepro::Preprocessor pp(file, diags);
    for (const auto& [kind, spec] : defines) {
        const size_t eq = spec.find('=');
        const std::string name = (eq == std::string::npos) ? spec : spec.substr(0, eq);
        const std::string value = (eq == std::string::npos) ? "" : spec.substr(eq + 1);
        if (kind == 'D') {
            pp.define(name, value);
        } else {
            pp.undefine(name);
        }
    }
    toks = pp.run(std::move(toks));

    if (diags.count()) {
        // Same stdout + renderDiags contract as cmdCheck, so a `-E` diagnostic
        // and a `check` diagnostic for the same file look the same.
        kirn::SourceMap sm(src);
        std::string out;
        kirn::renderDiags(file, sm, diags.diags(), false, false, out);
        std::cout << out;
        std::cout << file << ": " << diags.errorCount() << " error(s)\n";
        return 1;
    }

    for (const auto& t : toks)
        std::cout << kirn::tokName(t.kind) << '\t' << t.line << ':' << t.col
                  << '\t' << t.text << '\n';
    // Same trailing-Eof-excluded count cmdLex prints, for the same reason: the
    // Eof token is in the dump but is not a token of the program.
    std::cout << file << ": OK (" << (toks.empty() ? 0 : toks.size() - 1)
              << " tokens)\n";
    return 0;
}

  // --emit-hir / `kirnc hir`: lower the checked AST to HIR, verify it
  // structurally, and print the dump. Phase 3.
  //
  // The verify step runs unconditionally and is not optional. BUILDER-PLAN 4.5
  // keeps MIR a non-executable AOT feeder, and no phase introduces a MIR
  // interpreter, so the plan's original criterion for this phase ("preserves
  // results ... run after lower-verify vs direct run") is not satisfiable --
  // `lower-verify` is not defined anywhere in the repository. A structural
  // verifier is the honest replacement, and it is what LLVM and Swift rely on
  // at the equivalent stage. A dump that verifies is worth something; a dump
  // that does not is a screenshot of a bug.
  int cmdHir(const std::vector<std::string>& args, const char* toolName,
             const std::vector<kirn::prepro::CommandLineDefine>& defines) {
      std::vector<std::string> files;
      for (const auto& a : args) {
          if (a == "-h" || a == "--help") {
              std::cout << "usage: " << toolName << " <file.kn>\n"
                        << "  lower to HIR, verify it, print the dump\n";
              return 0;
          }
          if (!a.empty() && a[0] == '-') continue;
          files.push_back(a);
      }
      if (files.empty()) {
          std::cerr << "usage: " << toolName << " <file.kn>\n";
          return 2;
      }
      if (files.size() > 1) {
          std::cerr << toolName
                    << ": --emit-hir takes one file (HIR is built per module)\n";
          return 2;
      }
      const std::string& file = files[0];
      std::string src;
      if (!readSourceVerbatim(file, src)) {
          std::cerr << toolName << ": cannot open '" << file << "'\n";
          return 66;
      }
  
      kirn::DiagEngine diags;
      std::unique_ptr<kirn::sema::Checker> chk;
      auto body = frontEnd(file, src, diags, chk, defines);
      // errorCount(), not count(): a W0105 shadowing warning must not stop the
      // lowering. `count()` includes warnings, so the scoping regression fixture
      // -- which is full of deliberate shadowing -- exited 1 before HIR ran at
      // all. cmdCheck already uses errorCount() for the same reason.
      if (diags.errorCount()) {
          kirn::SourceMap sm(src);
          std::string out;
          kirn::renderDiags(file, sm, diags.diags(), false, false, out);
          std::cout << out;
          std::cout << file << ": " << diags.errorCount() << " error(s)\n";
          return 1;
      }
  
      kirn::hir::Context ctx;
      kirn::hir::Module mod =
          kirn::hir::lower(body, *chk, ctx, diags, kirn::hir::LowerOptions{});
      if (diags.errorCount()) {
          kirn::SourceMap sm(src);
          std::string out;
          kirn::renderDiags(file, sm, diags.diags(), false, false, out);
          std::cout << out;
          std::cout << file << ": " << diags.errorCount() << " error(s)\n";
          return 1;
      }
  
      // Verification is part of producing the dump, not a separate mode.
      auto violations = kirn::hir::verify(mod, ctx);
      if (!violations.empty()) {
          for (const auto& v : violations) {
              std::cout << file << ":" << v.span.line << ":" << v.span.col
                        << ": error[W9100]: HIR verification failed: " << v.message
                        << "\n";
          }
          std::cout << file << ": " << violations.size()
                    << " HIR verification failure(s)\n";
          return 65;
      }
  
      kirn::hir::dump(mod, ctx, std::cout);
      std::cout << file << ": OK (" << mod.items.size() << " item(s), "
                << mod.funcs.size() << " function(s), " << ctx.decls.size()
                << " decl(s), " << ctx.scopes.size() << " scope(s))\n";
      return 0;
  }
  
  // The front-end -> HIR -> verify -> MIR -> verify pipeline, shared by `rt`
  // (which dumps the CFG) and the new `--emit-llvm` (which lowers it to LLVM IR),
  // so the two verbs cannot drift. `rc` follows the stage convention: 66
  // (cannot open), 1 (front-end or HIR errors), 65 (structural verify
  // failures). On rc != 0, `o.err` carries the fully rendered, ready-to-print
  // text; on rc == 0 the program fills `o.prog` with the verified MIR. Bytes
  // match exactly what `cmdRt` produced historically -- goldens pin that text.
  MirOutcome produceMir(
      const std::string& file, const char* toolName, bool strict,
      const std::vector<kirn::prepro::CommandLineDefine>& defines,
      bool optimize) {
      MirOutcome o;
      if (!readSourceVerbatim(file, o.src)) {
          o.rc = 66;
          o.err = std::string(toolName) + ": cannot open '" + file + "'\n";
          return o;
      }
      const std::string& src = o.src;
      kirn::DiagEngine diags;
      std::unique_ptr<kirn::sema::Checker> chk;
      auto body = frontEnd(file, src, diags, chk, defines);
      if (chk && chk->strictRequested()) strict = true;
      auto bail = [&](const char* what, const std::vector<kirn::ast::Span>& spans,
                      const std::vector<std::string>& msgs) {
          kirn::SourceMap sm(src);
          std::string out;
          for (size_t i = 0; i < msgs.size(); ++i) {
              out += file + ":"
                     + (spans[i].line ? std::to_string(spans[i].line) : std::string("1"))
                     + ":" + (spans[i].col ? std::to_string(spans[i].col) : std::string("1"))
                     + ": error[W9200]: " + what + ": " + msgs[i] + "\n";
          }
          out += file + ": " + std::to_string(msgs.size()) + " " + what + "\n";
          o.err = std::move(out);
          o.rc = 65;
      };
      if (diags.errorCount()) {
          kirn::SourceMap sm(src);
          std::string out;
          kirn::renderDiags(file, sm, diags.diags(), false, false, out);
          o.err = std::move(out);
          o.err += file + ": " + std::to_string(diags.errorCount()) + " error(s)\n";
          o.rc = 1;
          return o;
      }
  
      kirn::hir::Context ctx;
      kirn::hir::Module hm =
          kirn::hir::lower(body, *chk, ctx, diags, kirn::hir::LowerOptions{});
      if (diags.errorCount()) {
          kirn::SourceMap sm(src);
          std::string out;
          kirn::renderDiags(file, sm, diags.diags(), false, false, out);
          o.err = std::move(out);
          o.rc = 1;
          return o;
      }
      auto hv = kirn::hir::verify(hm, ctx);
      if (!hv.empty()) {
          std::vector<kirn::ast::Span> sp;
          std::vector<std::string> ms;
          for (const auto& v : hv) { sp.push_back(v.span); ms.push_back(v.message); }
          bail("HIR verification failure(s)", sp, ms);
          return o;
      }
  
      kirn::mir::Program mp = kirn::mir::build(hm, ctx, kirn::mir::BuildOptions{});
      auto mv = kirn::mir::verify(mp);
      if (!mv.empty()) {
          std::vector<kirn::ast::Span> sp;
          std::vector<std::string> ms;
          for (const auto& v : mv) { sp.push_back(v.span); ms.push_back(v.message); }
          bail("MIR verification failure(s)", sp, ms);
          return o;
      }

      if (optimize) {
          kirn::mir::optimizeConstants(mp);
          mv = kirn::mir::verify(mp);
          if (!mv.empty()) {
              std::vector<kirn::ast::Span> sp;
              std::vector<std::string> ms;
              for (const auto& v : mv) { sp.push_back(v.span); ms.push_back(v.message); }
              bail("optimized MIR verification failure(s)", sp, ms);
              return o;
          }
      }

      if (strict) {
          auto bv = kirn::mir::borrowCheck(mp);
          if (!bv.empty()) {
              std::vector<kirn::ast::Span> sp;
              std::vector<std::string> ms;
              for (const auto& v : bv) { sp.push_back(v.span); ms.push_back(v.message); }
              bail("strict borrow checking failure(s)", sp, ms);
              o.err = std::string("strict borrow checking failure(s): ") +
                      std::to_string(bv.size()) + " violation(s)\n" + o.err;
              return o;
          }
      }
  
      o.prog = std::make_unique<kirn::mir::Program>(std::move(mp));
      o.rc = 0;
      return o;
  }
  
  int cmdRt(const std::vector<std::string>& args, const char* toolName,
            const std::vector<kirn::prepro::CommandLineDefine>& defines) {
      std::vector<std::string> files;
      bool strict = false;
      bool optimize = false;
      for (const auto& a : args) {
          if (a == "-h" || a == "--help") {
              std::cout << "usage: " << toolName << " rt [--strict] [--opt] <file.kn>\n"
                        << "  lower through HIR to MIR, verify the CFG, print the dump\n"
                        << "  --strict also runs the MIR borrow checker\n"
                        << "  --opt runs conservative scalar optimization passes in MIR\n";
              return 0;
          }
          if (a == "--strict") { strict = true; continue; }
          if (a == "--opt") { optimize = true; continue; }
          if (!a.empty() && a[0] == '-') continue;
          files.push_back(a);
      }
      if (files.empty()) {
          std::cerr << "usage: " << toolName << " <file.kn>\n";
          return 2;
      }
      if (files.size() > 1) {
          std::cerr << toolName << ": rt takes one file (MIR is built per module)\n";
          return 2;
      }
      const std::string& file = files[0];
      MirOutcome m = produceMir(file, toolName, strict, defines, optimize);
      if (m.rc == 66) {
          std::cerr << m.err;
          return m.rc;
      }
      if (m.rc != 0) {
          std::cout << m.err;
          return m.rc;
      }
      kirn::mir::dump(*m.prog, std::cout);
      size_t blocks = 0, insts = 0;
      for (const auto& f : m.prog->funcs) {
          blocks += f.blocks.size();
          for (const auto& b : f.blocks) insts += b.insts.size();
      }
      std::cout << file << ": OK (" << m.prog->funcs.size() << " function(s), "
                << blocks << " block(s), " << insts << " instruction(s))\n";
      return 0;
  }
  
    int runProgram(const std::string& entryPath,
                   const std::vector<std::string>& dirs,
                   const std::map<std::string, std::string>& embedded = {},
                   const std::vector<std::string>& progArgs = {},
                   bool gc = false,
                   bool testMode = false,
                   const std::vector<kirn::prepro::CommandLineDefine>& defines = {}) {
      std::string src;
    if (!readFile(entryPath, src)) {
        std::cerr << "kirn: cannot read '" << entryPath << "'\n";
        return 66;
    }
    return runProgramSrc(entryPath, src, dirs, embedded, progArgs, gc,
                         testMode, defines);
}

// ---------------------------------------------------------------------------
// scaffolding: rust-style structure with Kirn folder names
// ---------------------------------------------------------------------------

[[maybe_unused]] int cmdNew(const std::string& name, bool lib) {
    if (name.empty() || name.find_first_of("/\\") != std::string::npos ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
            std::string::npos) {
        std::cerr << "kirn new: '" << name << "' is not a valid package name\n";
        return 1;
    }
    const fs::path root(name);
    if (fs::exists(root)) {
        std::cerr << "kirn new: '" << name << "' already exists\n";
        return 1;
    }

    Manifest m;
    m.name = name;
    m.version = "0.0.1-b3";
    m.type = lib ? "pat" : "app";
    m.description = lib ? "A Kirn pat" : "A Kirn application";
    m.license = "MIT";
    m.docs = "docs/index.md";
    m.readme = "README.md";
    m.author = "Your Name <you@example.com>";
    m.repo = "github.com/pats-regestry/" + name;
    m.homepage = "https://github.com/pats-regestry/" + name;
    m.authors.push_back("Your Name <you@example.com>");
    if (lib) {
        m.tags.push_back("utility");
        m.keywords.push_back("kirn");
        m.keywords.push_back(name);
    }
    m.gitIgnoreExtra.push_back(".pats-regestry.toml");
    m.gitIgnoreExtra.push_back(".pats-sha");

    const std::string gitignore =
        "# kirn build output\n"
        "build/\n"
        "# installed dependencies\n"
        "pats/\n"
        "# cached registry copy + temp git sha during install/update\n"
        ".pats-regestry.toml\n"
        ".pats-sha\n"
        "# editor/OS noise\n"
        ".vscode/\n.idea/\n*.swp\nThumbs.db\n.DS_Store\n";

    if (lib) {
        m.main = "code/pin.kn";
        ::writeManifest(root, m);

        // pin.kn is the package initializer + public-API aggregator. It runs
        // once when the package is imported and re-exports the package's
        // `pub` surface (Python __init__ analogue).
        writeFile(root / "code" / "pin.kn",
                  "## " + name + " - a Kirn pat.\n"
                  "##\n"
                  "## This pin.kn file is the package's public-API aggregator.\n"
                  "## It runs once when the package is imported, then the\n"
                  "## package's `pub` surface is available on the module.\n"
                  "## Doc comments starting with '##' sit above each `pub`:\n"
                  "## `kirn doc " + name + "` turns them into a browsable API\n"
                  "## reference.\n\n"
                  "## Say hello to someone.\n"
                  "pub fn hello(who: string) -> string {\n"
                  "    return \"hello from " + name + ", \" + who + \"!\";\n}\n\n"
                  "## Shout it louder.\n"
                  "pub fn shout(who: string) -> string {\n"
                  "    s = hello(who);\n"
                  "    out = \"\";\n"
                  "    for ch in s {\n"
                  "        c = ord(ch);\n"
                  "        if c >= 97 and c <= 122 {\n"
                  "            c = c - 32;\n"
                  "        }\n"
                  "        out = out + chr(c);\n"
                  "    }\n"
                  "    return out;\n}\n");

        writeFile(root / "tests" / (name + "_test.kn"),
                  "# tests live in tests/ and are named <file>_test.kn\n"
                  "# run them all with:  kirn test .\n"
                  "# (import the package's pin.kn initializer; installed\n"
                  "#  consumers import it by name: `import \"" + name + "\"`)\n\n"
                  "import \"code/pin.kn\" as " + name + ";\n\n"
                  "fn main() -> none {\n"
                  "    assert_eq(" + name + ".hello(\"no one\"),\n"
                  "              \"hello from " + name + ", no one!\");\n"
                  "    print(\"all tests passed\");\n}\n");

        writeFile(root / "docs" / "index.md",
                  "# " + name + "\n\n" + m.description +
                      ".\n\n## Install\n\n```bash\n"
                      "kirn install github.com/pats-regestry/" + name +
                      "\n```\n\n## Usage\n\n```kirn\n"
                      "import \"" + name + "\"\n\n"
                      "print(" + name + ".hello(\"world\"))\n```\n");

        writeFile(root / "README.md",
                  "# " + name + "\n\n" + m.description +
                      ".\n\nDocs live in `docs/index.md` (the manifest's "
                      "`docs` entry). Regenerate the API section with:\n\n"
                      "```bash\nkirn doc " + name + "\nkirn test .\n"
                      "```\n\n## License\n\nMIT\n");
        writeFile(root / "LICENSE",
                  "MIT License\n\nCopyright (c) 2026 " + name +
                      " authors\n\nPermission is hereby granted, free of "
                      "charge, to any person obtaining a copy of this software "
                      "to deal in the Software without restriction.\n");
        writeFile(root / ".gitignore", gitignore);

        std::cout << "created pat '" << name << "'\n"
                  << "  " << name << "/kirn.toml      manifest\n"
                  << "  code/pin.kn   package initializer + pub API\n"
                  << "  tests/          *_test.kn files\n"
                  << "  docs/           markdown docs\n"
                  << "next:\n"
                  << "  cd " << name << " && kirn build pat && kirn test .\n";
    } else {
        m.main = "code/main.kn";
        ::writeManifest(root, m);

        writeFile(root / "code" / "main.kn",
                  "# " + name + " - a Kirn application.\n\n"
                  "# The error batteries ship in the prelude: bail/ensure,\n"
                  "# ok/err, and the type-erased error need no import.\n"
                  "fn greeting(user: Str) -> result[Str] {\n"
                  "    ensure(user != \"\", \"a user is required\");\n"
                  "    if user == \"root\" { bail(\"root is not allowed\"); }\n"
                  "    return f\"hello from " + name + ", {user}!\";\n"
                  "}\n\n"
                  "fn main() -> none {\n"
                  "    print(\"hello from " + name + "\");\n"
                  "    match greeting(\"world\") {\n"
                  "        case ok(msg) { print(msg); }\n"
                  "        case err(e) { print(error.display(e)); }\n"
                  "    }\n"
                  "}\n");

        writeFile(root / "tests" / "main_test.kn",
                  "# tests live in tests/ and are named <file>_test.kn\n"
                  "# run them all with:  kirn test .\n\n"
                  "fn main() -> none {\n"
                  "    assert_eq(2 + 2, 4);\n"
                  "    # prelude error batteries need no import here either\n"
                  "    match ok(7) {\n"
                  "        case ok(v) { assert_eq(v, 7); }\n"
                  "        case err(_) { assert(false); }\n"
                  "    }\n"
                  "    print(\"all tests passed\");\n}\n");

        writeFile(root / "docs" / "index.md",
                  "# " + name + "\n\n" + m.description + ".\n\n## Run\n\n```"
                  "bash\nkirn run\nkirn test .\nkirn build\n```\n");

        writeFile(root / "README.md",
                  "# " + name + "\n\n" + m.description +
                      ".\n\n## Run\n\n```bash\nkirn run\n```\n");
        writeFile(root / ".gitignore", gitignore);

        std::cout << "created project '" << name << "'\n"
                  << "  " << name << "/kirn.toml      manifest\n"
                  << "  code/main.kn    entry point\n"
                  << "  tests/          *_test.kn files\n"
                  << "  docs/           project docs\n"
                  << "next:\n"
                  << "  cd " << name << " && kirn run\n";
    }
    return 0;
}

// ---------------------------------------------------------------------------
// package sources: local path | git repo | Pats Registry
// ---------------------------------------------------------------------------

struct PkgRef {
    std::string spec;      // normalized repo path or local dir
    std::string tag;
    std::string destName;  // directory name under pats/ or ~/.kirn/pats
    enum class Kind { Path, Git } kind = Kind::Git;
};

bool parsePkgRef(const std::string& raw, PkgRef& ref) {
    std::string spec = raw;
    size_t at = spec.find('@');
    if (at != std::string::npos && spec.find(':') == std::string::npos &&
        at > 0 && spec[0] != '.' && spec[0] != '/' && spec[0] != '\\') {
        ref.tag = spec.substr(at + 1);
        if (ref.tag.empty()) {
            std::cerr << "kirn install: empty version in '" << raw << "'\n";
            return false;
        }
        spec = spec.substr(0, at);
    }

    fs::path asPath(spec);
    bool looksLocal = asPath.is_absolute() ||
                      (!spec.empty() &&
                       (spec[0] == '.' || spec[0] == '/' || spec[0] == '\\'));
    if (looksLocal) {
        if (asPath.extension() == ".pat") return true;  // handled later
        if (!fs::is_directory(asPath)) {
            std::cerr << "kirn install: local package '" << raw
                      << "' does not exist\n";
            return false;
        }
        ref.kind = PkgRef::Kind::Path;
        ref.spec = fs::absolute(asPath).string();
        {   // prefer the manifest name over the folder name
            Manifest pm = readManifest(asPath);
            ref.destName = !pm.name.empty()
                               ? pm.name
                               : lastSegment(trimSlashes(spec));
        }
    } else {
        size_t slashes = std::count(spec.begin(), spec.end(), '/');
        if (slashes == 1) spec = "github.com/" + spec;   // user/repo shorthand
        if (std::count(spec.begin(), spec.end(), '/') < 2) {
            std::cerr << "kirn install: '" << raw
                      << "' is not user/repo, github.com/user/repo, a path,"
                         " or a registry name\n";
            return false;
        }
        ref.kind = PkgRef::Kind::Git;
        ref.spec = trimSlashes(spec);
        ref.destName = lastSegment(ref.spec);
    }
    if (ref.destName.empty() || ref.destName == "." || ref.destName == "..") {
        std::cerr << "kirn install: cannot derive a package name from '"
                  << raw << "'\n";
        return false;
    }
    return true;
}

// repo = "owner/repo" -> "github.com/owner/repo", the shorthand the clone
// pipeline expects ("https://" + spec + ".git")
static std::string patUrl(const std::string& repo) {
    std::string u = repo;
    if (u.find('/') != std::string::npos && u.rfind("github.com/", 0) != 0)
        u = "github.com/" + u;
    return u;
}

// enumerate [pats."<name>"] entries from a Pats Registry index (registry.toml).
// tomlmini folds section headers into flat kv keys ("pats.<name>.<key>"), so
// unlike the old [[lib]] rows these arrive in Doc::kv, not Doc::tables.
static std::vector<std::pair<std::string, std::map<std::string, std::string>>>
enumPats(const Doc& d) {
    std::vector<std::pair<std::string, std::map<std::string, std::string>>> out;
    const std::string prefix = "pats.";
    for (const auto& [k, raw] : d.kv) {
        if (k.rfind(prefix, 0) != 0) continue;
        size_t last = k.rfind('.');
        if (last == std::string::npos) continue;
        std::string name =
            kirn::tomlmini::unquote(k.substr(prefix.size(), last - prefix.size()));
        if (name.empty()) continue;
        std::string key = k.substr(last + 1);
        auto it = std::find_if(out.begin(), out.end(),
                               [&](const auto& p) { return p.first == name; });
        if (it == out.end()) {
            out.push_back({name, {}});
            it = out.end() - 1;
        }
        it->second[key] = kirn::tomlmini::unquote(raw);
    }
    return out;
}

// resolve a bare library name through the Pats Registry
// (github.com/pats-regestry/pats -> registry.toml, [pats."<name>"] sections)
bool lookupRegistry(const std::string& name, std::string& url) {
    const std::string cache = ".pats-regestry.toml";
    // refresh the cached registry copy; fall back to it when offline
    std::system("curl -s --max-time 15 -o .pats-regestry.toml "
                "https://raw.githubusercontent.com/pats-regestry/pats/main/"
                "registry.toml");
    std::string text;
    if (!readFile(cache, text)) return false;
    Doc d = kirn::tomlmini::parse(text);
    for (const auto& [pname, kv] : enumPats(d)) {
        if (pname != name) continue;
        auto u = kv.find("repo");
        if (u != kv.end() && !u->second.empty()) {
            url = patUrl(u->second);
            return true;
        }
        return false;
    }
    return false;
}

std::string gitHeadSha(const fs::path& dir) {
    std::string cmd = "git -C \"" + dir.string() + "\" rev-parse HEAD 2>" + shellNullDevice();
    // capture via temp file (system() has no portable pipe-back)
    std::string tmp = ".pats-sha";
    std::string full = cmd + " > \"" + tmp + "\"";
    if (std::system(full.c_str()) != 0) return "";
    std::string sha;
    readFile(tmp, sha);
    std::remove(tmp.c_str());
    while (!sha.empty() && (sha.back() == '\n' || sha.back() == '\r'))
        sha.pop_back();
    return sha.size() >= 7 ? sha.substr(0, 12) : sha;
}

// copy a package source into place; returns manifest of the installed copy
bool materializePackage(const PkgRef& ref, const fs::path& dest,
                        Manifest& outManifest, std::string& commitSha) {
    std::error_code ec;
    if (ref.kind == PkgRef::Kind::Path) {
        fs::remove_all(dest, ec);
        if (ec) {
            std::cerr << "kirn install: cleanup failed: " << ec.message()
                      << "\n";
            return false;
        }
        if (!copyTree(ref.spec, dest)) return false;
        commitSha.clear();
    } else {
if (std::system(("git --version >" + std::string(shellNullDevice()) + " 2>" + shellNullDevice()).c_str()) != 0) {
            std::cerr << "kirn install: git not found on PATH\n";
            return false;
        }
        fs::remove_all(dest, ec);
        fs::create_directories(dest.parent_path(), ec);
        std::string url = "https://" + ref.spec + ".git";
        std::string cmd =
            "git clone --quiet --depth 1" +
            std::string(ref.tag.empty() ? "" : " --branch " + ref.tag) + " " +
            url + " \"" + dest.string() + "\"";
        if (std::system(cmd.c_str()) != 0) {
            std::cerr << "kirn install: git clone failed for " << url << "\n";
            return false;
        }
        commitSha = gitHeadSha(dest);
        fs::remove_all(dest / ".git", ec);   // keep installs lean
    }
    outManifest = readManifest(dest);
    if (outManifest.name.empty())
        outManifest.name = ref.destName;   // manifest-less packages still work
    return true;
}

void upsertLock(std::vector<LockEntry>& locks, LockEntry e) {
    for (auto& x : locks)
        if (x.name == e.name) {
            x = e;
            return;
        }
    locks.push_back(e);
}

int installOne(const PkgRef& ref, const std::string& raw, bool global_,
               bool record, int depth = 0);

// Driver/tool warnings are not source-located, so they carry the W90xx band
// (W9001 dep path, W9002 no entry, W9003 unreadable entry, W9004 no runner,
// W9005 bundle failed, W9006 PATH update, W9007 toolchain, W9008 legacy env)
// instead of a W01xx lint code, and print as `warning[W90xx]: ...`.

// install the [dependencies] declared by the package at pkgDir
static void installPkgDeps(const Manifest& pkg, const fs::path& pkgDir,
                           bool global_, int depth) {
    if (depth > 8) return;
    for (const auto& [name, spec] : pkg.deps) {
        // already present in the target root?
        if (fs::exists(pkgBase(global_) / name)) continue;
        PkgRef dref;
        dref.destName = name;
        if (spec.count("path")) {
            fs::path p = fs::path(spec.at("path"));
            if (p.is_relative()) p = pkgDir / p;
            if (!fs::exists(p)) {
                std::cerr << "  warning[W9001]: dependency '" << name
                          << "' path not found: " << p.string() << "\n";
                continue;
            }
            dref.kind = PkgRef::Kind::Path;
            dref.spec = p.string();
        } else if (spec.count("git")) {
            dref.kind = PkgRef::Kind::Git;
            dref.spec = spec.at("git");
            if (spec.count("tag")) dref.tag = spec.at("tag");
        } else if (spec.count("version")) {
            std::string url;
            if (!lookupRegistry(name, url)) continue;
            dref.kind = PkgRef::Kind::Git;
            dref.spec = url;
        } else
            continue;
        installOne(dref, dref.spec, global_, /*record=*/false, depth + 1);
    }
}

// bundled standalone binaries (P1): helpers defined with the build plumbing
std::string hostTarget();
std::string hostExeSuffix();
std::string ensureRunner();
std::string bundleTail(const std::string& name, const std::string& version,
                       const std::string& target, const std::string& entry,
                       const std::string& entrySrc,
                       const std::map<std::string, std::string>& embedded);
bool bundleBinary(const std::string& runner, const fs::path& out,
                  const std::string& payload, std::string& err);
bool gatherEmbedded(const std::string& entry, const std::string& mainSrc,
                    std::map<std::string, std::string>& embedded,
                    const std::vector<std::string>& extraDirs = {});

// directory containing this kirn executable (for exe-relative stdlib etc.)
std::string selfExeDir() {
    char exeBuf[MAX_PATH * 2];
    GetModuleFileNameA(nullptr, exeBuf, sizeof exeBuf);
    std::string self(exeBuf);
    size_t ds = self.find_last_of("/\\");
    return ds == std::string::npos ? "." : self.substr(0, ds);
}

// One installation-root rule for every resource lookup.  KIRN_ROOT is the
// explicit relocation override; KIRN_PREFIX is the install-prefix equivalent
// used by package managers. Otherwise both a source checkout
// (<root>/build/kirn) and an installed tree (<root>/bin/kirn) resolve to the
// directory containing stdlib, src, and tools. Keeping this decision in one
// function prevents each backend from inventing a different relative path.
std::string resourceRoot() {
    if (const char* env = std::getenv("KIRN_ROOT"); env && *env)
        return fs::path(env).lexically_normal().generic_string();
    if (const char* env = std::getenv("KIRN_PREFIX"); env && *env)
        return fs::path(env).lexically_normal().generic_string();
    fs::path exe(selfExeDir());
    return exe.parent_path().lexically_normal().generic_string();
}

// Install one resolved reference. Returns process exit code.
// Package layout (like cargo/npm hybrids):
//   pat -> <base>/<name>              (importable, registered in the lock)
//   app -> <base>/<name>              (sources stay importable/runnable)
//          + <bin>/<name>              real bundled executable: local
//          ./pats/bin, global ~/.kirn/apps/bin (+ PATH entry for global)
int installOne(const PkgRef& ref, const std::string& raw, bool global_,
               bool record, int depth) {
    fs::path base = pkgBase(global_);
    const fs::path libDest = pkgBase(global_) / ref.destName;
    const fs::path appBin = appsBinDir(global_);

    Manifest pkg;
    std::string sha;
    if (!materializePackage(ref, libDest, pkg, sha)) return 1;

    // bring the package's own dependencies along (transitively)
    if (!pkg.deps.empty()) installPkgDeps(pkg, libDest, global_, depth);

    bool isApp = pkg.type == "app";
    if (isApp) {
        // Install a REAL executable (prebuilt runner + appended app sources),
        // like `go install`. The old Windows-only .cmd batch shim was dead
        // weight on POSIX.
        std::error_code ec;
        fs::create_directories(appBin, ec);
        std::string binFile =
            (appBin / (ref.destName + hostExeSuffix())).generic_string();
        std::string entry = ::resolveEntry(pkg, libDest);
        if (entry.empty()) {
            std::cerr << "  warning[W9002]: app '" << ref.destName
                      << "' has no entry point; sources installed but not "
                         "launchable\n";
        } else {
            std::string mainSrc;
            if (!readFile((libDest / entry).generic_string(), mainSrc)) {
                std::cerr << "  warning[W9003]: cannot read " << entry << "\n";
            } else {
                // resolve the app's local modules from inside its tree
                std::string old = fs::current_path().generic_string();
                std::error_code cec;
                fs::current_path(libDest, cec);
                std::map<std::string, std::string> embedded;
                // gatherEmbedded's probing dirs resolve against CWD (= libDest
                // here); hand it the tool's own stdlib explicitly
                gatherEmbedded(entry, mainSrc, embedded,
                               {(fs::path(selfExeDir()) / ".." / "stdlib")
                                    .generic_string()});
                fs::current_path(old, cec);
                std::string runner = ensureRunner();
                std::string err;
                if (runner.empty())
                    std::cerr
                        << "  warning[W9004]: interpreter runner unavailable; app "
                           "sources installed but not launchable\n";
                else if (!bundleBinary(runner, binFile,
                                       bundleTail(pkg.name, pkg.version,
                                                  hostTarget(), entry,
                                                  mainSrc, embedded),
                                       err))
                    std::cerr << "  warning[W9005]: " << err << "\n";
            }
        }
        if (global_) {
            if (ensureUserPathContains((fs::absolute(appBin) / "").string()))
                std::cout << "  PATH updated - restart your shell to use '"
                          << ref.destName << "' anywhere\n";
            else
                std::cerr << "  warning[W9006]: could not update PATH\n";
        } else {
            std::cout << "  app binary: "
                      << fs::absolute(appBin).generic_string() << "/"
                      << ref.destName << hostExeSuffix() << "\n";
        }
    }

    if (!global_ && record) {
        // record dependency + lock entry in this project
        Manifest proj = readManifest(".");
        Deps::mapped_type spec;
        if (ref.kind == PkgRef::Kind::Path)
            spec["path"] = raw;
        else
            spec["git"] = ref.spec;
        if (!ref.tag.empty()) spec["tag"] = ref.tag;
        proj.deps[ref.destName] = spec;
        ::writeManifest(".", proj);

        std::vector<LockEntry> locks = readLock(".");
        LockEntry le;
        le.name = ref.destName;
        le.source = ref.kind == PkgRef::Kind::Path ? "path" : "git";
        le.url = ref.spec;
        le.tag = ref.tag;
        le.commit = sha;
        le.version = pkg.version;
        le.installed = todayIso();
        upsertLock(locks, le);
        writeLock(".", locks);
    }

    std::cout << (record ? "installed " : "installed ")
              << (ref.kind == PkgRef::Kind::Path ? raw : ref.spec);
    if (!ref.tag.empty()) std::cout << "@" << ref.tag;
    std::cout << " (" << (pkg.version.empty() ? "?" : pkg.version) << ", "
              << (isApp ? "app" : "pat") << ") -> " << (libDest / "").string()
              << (global_ ? "  [global]" : "") << "\n";
    return 0;
}

// resolve a raw spec (bare registry name | path | user/repo | .pat)
static bool resolveRaw(const std::string& raw, PkgRef& ref);
int unpackPat(const std::string& raw, bool global_);
static bool resolveRaw(const std::string& raw, PkgRef& ref) {
    // .pat bundle?
    if (fs::is_regular_file(raw) && fs::path(raw).extension() == ".pat")
        return unpackPat(raw, /*global_=*/false) == 0;
    // local directory -> install by its manifest name
    if (fs::is_directory(raw)) {
        Manifest pm = readManifest(raw);
        std::string n = pm.name;
        if (n.empty()) {
            std::string base = fs::path(raw).filename().string();
            n = base.empty() ? fs::path(fs::absolute(raw)).filename().string()
                             : base;
        }
        if (n.empty()) {
            std::cerr << "kirn install: cannot derive a package name from '"
                      << raw << "'\n";
            return false;
        }
        ref.kind = PkgRef::Kind::Path;
        ref.spec = raw;
        ref.destName = n;
        return true;
    }
    // bare name -> look it up in the Pats Registry
    bool isBareName =
        raw.find('/') == std::string::npos &&
        raw.find('\\') == std::string::npos && raw.find(':') == std::string::npos &&
        !raw.empty() && raw[0] != '.' && !fs::is_directory(raw);
    if (isBareName) {
        std::string url;
        if (!lookupRegistry(raw, url)) {
            std::cerr << "kirn install: '" << raw
                      << "' not found in the Pats Registry\n"
                      << "  browse: https://github.com/pats-regestry/pats\n";
            return false;
        }
        ref.kind = PkgRef::Kind::Git;
        ref.spec = url;
        ref.destName = raw;
        return true;
    }
    return parsePkgRef(raw, ref);
}

[[maybe_unused]] int cmdInstall(const std::string& raw, bool global_) {
    PkgRef ref;
    if (!resolveRaw(raw, ref)) return 1;
    return installOne(ref, raw, global_, /*record=*/true);
}

// `kirn add` — npm-install / go-mod-tidy style sync.
//   kirn add <pkg>...   resolve + install + record each dependency
//   kirn add            (no args) tidy: install every manifest dep that is
//                       missing from pats/
[[maybe_unused]] int cmdAdd(const std::vector<std::string>& pkgs) {
    if (pkgs.empty()) {
        Manifest proj = readManifest(".");
        if (proj.deps.empty()) {
            std::cout << "nothing to sync ([dependencies] is empty)\n";
            return 0;
        }
        int rc = 0, done = 0;
        for (const auto& [name, spec] : proj.deps) {
if (fs::exists(pkgBase(false) / name)) continue;
            PkgRef ref;
            ref.destName = name;
            if (spec.count("path")) {
                ref.kind = PkgRef::Kind::Path;
                ref.spec = spec.at("path");
            } else if (spec.count("git")) {
                ref.kind = PkgRef::Kind::Git;
                ref.spec = spec.at("git");
                if (spec.count("tag")) ref.tag = spec.at("tag");
            } else if (spec.count("version")) {
                std::string url;
                if (!lookupRegistry(name, url)) {
                    std::cerr << "kirn add: '" << name
                              << "' not found in the Pats Registry\n";
                    rc = 1;
                    continue;
                }
                ref.kind = PkgRef::Kind::Git;
                ref.spec = url;
            } else
                continue;
            if (installOne(ref, ref.spec, false, /*record=*/false) == 0) ++done;
            else rc = 1;
        }
        std::cout << "synced " << done << " package"
                  << (done == 1 ? "" : "s") << "\n";
        return rc;
    }
    int rc = 0;
    for (const auto& p : pkgs) {
        PkgRef ref;
        if (!resolveRaw(p, ref)) {
            rc = 1;
            continue;
        }
        if (installOne(ref, p, false, /*record=*/true) != 0) rc = 1;
    }
    return rc;
}

[[maybe_unused]] int cmdUpdate(const std::string& only) {
    Manifest proj = readManifest(".");
    std::vector<LockEntry> locks = readLock(".");
    if (proj.deps.empty()) {
        std::cout << "no dependencies to update\n";
        return 0;
    }
    int rc = 0;
    for (const auto& [name, spec] : proj.deps) {
        if (!only.empty() && name != only) continue;
        PkgRef ref;
        ref.destName = name;
        if (spec.count("path")) {
            ref.kind = PkgRef::Kind::Path;
            ref.spec = spec.at("path");
        } else if (spec.count("git")) {
            ref.kind = PkgRef::Kind::Git;
            ref.spec = spec.at("git");
        } else if (spec.count("version")) {
            std::string url;
            if (!lookupRegistry(name, url)) {
                std::cerr << "kirn update: '" << name
                          << "' not found in the Pats Registry\n";
                rc = 1;
                continue;
            }
            ref.kind = PkgRef::Kind::Git;
            ref.spec = url;
        } else {
            continue;
        }
        ref.tag = spec.count("tag") ? spec.at("tag") : "";

        Manifest pkg;
        std::string sha;
        if (!materializePackage(ref, pkgBase(false) / name, pkg, sha)) {
            rc = 1;
            continue;
        }
        LockEntry le;
        le.name = name;
        le.source = ref.kind == PkgRef::Kind::Path ? "path" : "git";
        le.url = ref.spec;
        le.tag = ref.tag;
        le.commit = sha;
        le.version = pkg.version;
        le.installed = todayIso();
        upsertLock(locks, le);
        std::cout << "updated " << name << " -> "
                  << (pkg.version.empty() ? "?" : pkg.version)
                  << (sha.empty() ? "" : " (" + sha + ")") << "\n";
    }
    writeLock(".", locks);
    return rc;
}

[[maybe_unused]] int cmdRemove(const std::string& name) {
    Manifest proj = readManifest(".");
    std::vector<LockEntry> locks = readLock(".");
    bool hadDep = proj.deps.erase(name) > 0;
    size_t before = locks.size();
    locks.erase(std::remove_if(locks.begin(), locks.end(),
                               [&](const LockEntry& l) {
                                   return l.name == name;
                               }),
                locks.end());
    std::error_code ec;
    fs::remove_all(pkgBase(false) / name, ec);
    fs::remove_all(fs::path("pats") / "bin" / name, ec);
    fs::remove_all(fs::path("pats") / "bin" / (name + ".exe"), ec);
    ::writeManifest(".", proj);
    writeLock(".", locks);
    std::cout << "removed " << name;
    if (!hadDep && locks.size() == before)
        std::cout << " (was not a recorded dependency)";
    std::cout << "\n";
    return 0;
}

[[maybe_unused]] int cmdList() {
    auto show = [](const char* label, const fs::path& base) {
        std::error_code ec;
        if (!fs::is_directory(base)) return;
        for (fs::directory_iterator it(base, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (ec || !it->is_directory(ec)) continue;
            std::string fn = it->path().filename().string();
            if (fn == "bin") continue;   // app bins
            Manifest m = readManifest(it->path());
            std::cout << label << fn << " "
                      << (m.version.empty() ? "?" : m.version);
            if (!m.description.empty())
                std::cout << "  # " << m.description;
            std::cout << "\n";
        }
    };
    show("", fs::path("pats"));
    if (!globalPkgDir().empty()) {
        show("[global] ", fs::path(globalPkgDir()));
        // globally installed apps (real binaries under ~/.kirn/apps/bin)
        std::error_code ec;
        fs::path bin(globalAppsBinDir());
        if (fs::is_directory(bin))
            for (fs::directory_iterator it(bin, ec), end; !ec && it != end;
                 it.increment(ec)) {
                if (ec || !it->is_regular_file(ec)) continue;
                std::string fn = it->path().filename().string();
                if (fn == "kirnrt" || fn == "kirnrt.exe") continue;
                if (fn.ends_with(".exe"))
                    fn = fn.substr(0, fn.size() - 4);
                std::cout << "[global:bin] " << fn << "\n";
            }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// kirn clone — clone any git repo (shorthand-aware)
//   kirn clone user/repo            -> github.com/user/repo
//   kirn clone github.com/u/r       full host forms work too
//   kirn clone https://host/u/r
//   kirn clone <spec> --full        keep full history (default: depth 1)
// ---------------------------------------------------------------------------

[[maybe_unused]] int cmdClone(const std::string& spec, bool full) {
    if (std::system(("git --version >" + std::string(shellNullDevice()) + " 2>" + shellNullDevice()).c_str()) != 0) {
        std::cerr << "kirn clone: git not found on PATH\n";
        return 1;
    }
    std::string url = spec;
    if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0 ||
        url.rfind("git@", 0) == 0 || url.find("://") != std::string::npos) {
        // already a URL
    } else {
        // bare user/repo -> assume github; host/u/r keeps its host
        size_t slash = url.find('/');
        std::string head =
            slash == std::string::npos ? url : url.substr(0, slash);
        bool hasHost = head.find('.') != std::string::npos ||
                       head.find(':') != std::string::npos;
        if (!hasHost) url = "github.com/" + url;
        url = "https://" + url + ".git";
    }
    // destination dir = repo name
    std::string name = spec;
    while (!name.empty() && name.back() == '/') name.pop_back();
    size_t s2 = name.find_last_of('/');
    name = s2 == std::string::npos ? name : name.substr(s2 + 1);
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".git") == 0)
        name.erase(name.size() - 4);
    if (fs::exists(name)) {
        std::cerr << "kirn clone: '" << name << "' already exists here\n";
        return 1;
    }
    std::string cmd =
        "git clone --quiet" + std::string(full ? "" : " --depth 1") + " " +
        url + " \"" + name + "\"";
    std::cout << "cloning " << url << " ...\n";
    int rc = std::system(cmd.c_str());
    if (rc != 0) {
        std::cerr << "kirn clone: failed (" << rc << ")\n";
        return rc == 0 ? 1 : rc;
    }
    Manifest m = readManifest(name);
    std::cout << "cloned into ./" << name;
    if (!m.name.empty())
        std::cout << " - " << m.name << " v"
                  << (m.version.empty() ? "?" : m.version)
                  << (m.type == "pat" ? " [pat]" : " [app]");
    std::cout << "\nnext:\n  cd " << name << " && kirn run | kirn test .\n";
    return 0;
}

// ---------------------------------------------------------------------------
// kirn list online — browse the Pats Registry
// ---------------------------------------------------------------------------

[[maybe_unused]] int cmdListOnline() {
    const std::string cache = ".pats-regestry.toml";
    std::system("curl -s --max-time 15 -o .pats-regestry.toml "
                "https://raw.githubusercontent.com/pats-regestry/pats/main/"
                "registry.toml");
    std::string text;
    if (!readFile(cache, text)) {
        std::cerr << "kirn list online: cannot reach "
                     "raw.githubusercontent.com/pats-regestry/pats\n";
        return 1;
    }
    Doc d = kirn::tomlmini::parse(text);
    struct Row { std::string name, desc, url, ver; };
    std::vector<Row> rows;
    // [pats."<name>"] sections arrive as flat kv keys ("pats.<name>.<key>")
    for (const auto& [pname, kv] : enumPats(d)) {
        auto g = [&](const char* k) {
            auto it = kv.find(k);
            return it == kv.end() ? "" : it->second;
        };
        // advertise the latest release (optional per-pat)
        rows.push_back({pname, g("license"), patUrl(g("repo")), g("latest")});
    }
    if (rows.empty()) {
        std::cout << "registry is empty (be the first to publish!)\n";
        return 0;
    }
    size_t wName = 4, wVer = 7;
    for (const auto& r : rows) {
        if (r.name.size() > wName) wName = r.name.size();
        if (r.ver.size() > wVer) wVer = r.ver.size();
    }
    std::cout << "NAME" << std::string(wName - 4 + 2, ' ') << "VERSION"
              << std::string(wVer - 7 + 2, ' ') << "URL\n";
    for (const auto& r : rows) {
        std::cout << r.name << std::string(wName - r.name.size() + 2, ' ')
                  << (r.ver.empty() ? "?" : r.ver)
                  << std::string(wVer - r.ver.size() + 2, ' ') << r.url
                  << "\n";
        if (!r.desc.empty())
            std::cout << std::string(wName + wVer + 6, ' ') << "# " << r.desc
                      << "\n";
    }
    std::cout << rows.size() << " package(s)\ninstall with: kirn install "
              << "<name>\n";
    return 0;
}

bool isTestFile(const fs::path& p) {
    std::string n = p.filename().string();
    const std::string suffix = "_test.kn";
    return p.extension() == ".kn" && n.size() > suffix.size() &&
           n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void collectTestFiles(const fs::path& dir, std::vector<fs::path>& out) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (ec) break;
        const fs::path& p = it->path();
        std::string fn = p.filename().string();
        if (fn == "pats" || fn == "build" || fn == ".git") {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && isTestFile(p)) out.push_back(p);
    }
    // Sort before returning. recursive_directory_iterator yields readdir order,
    // which is filesystem-dependent -- ext4 happens to hand back a creation
    // order that looks alphabetical here, but ext3, APFS, NTFS and overlayfs do
    // not. Without this, `kirn test` output (and therefore the recorded golden
    // for it) changes when the same tree is checked out on a different machine.
    // This is the same rule as reproducible-builds commandment 4: never let
    // filesystem-readdir order reach an output.
    std::sort(out.begin(), out.end());
}

[[maybe_unused]] int cmdTest(const std::vector<std::string>& args, size_t from) {
    std::vector<fs::path> files;
    if (from == args.size() || args[from] == ".") {
        collectTestFiles(".", files);
        if (files.empty()) {
            std::cout << "no *_test.kn files found\n";
            return 0;
        }
    } else {
        bool any = false;
        for (size_t i = from; i < args.size(); ++i) {
            fs::path p(args[i]);
            if (fs::is_directory(p)) {
                collectTestFiles(p, files);
                any = true;
            } else if (isTestFile(p)) {
                files.push_back(p);
                any = true;
            } else {
                std::cerr << "kirn test: '" << args[i]
                          << "' is not a <name>_test.kn file or directory\n";
                return 64;
            }
        }
        if (!any) return 64;
    }

    // test files live under tests/, but imports resolve from the project root
    auto dirs = libDirsFor(".");
    if (std::find(dirs.begin(), dirs.end(), ".") == dirs.end())
        dirs.push_back(".");
    // the repo ships its stdlib as Kirn source under ./stdlib; tests import it
    if (std::find(dirs.begin(), dirs.end(), "./stdlib") == dirs.end())
        dirs.push_back("./stdlib");
    if (std::find(dirs.begin(), dirs.end(), "stdlib") == dirs.end())
        dirs.push_back("stdlib");
    int pass = 0, fail = 0;
    for (const auto& f : files) {
        std::cout << "test " << f.string() << " ... " << std::flush;
        int rc = runProgram(f.string(), dirs, {}, {}, false, true);
        if (rc == 0) {
            std::cout << "PASS\n";
            ++pass;
        } else {
            std::cout << "FAIL (rc=" << rc << ")\n";
            ++fail;
        }
    }
    std::cout << pass << " passed, " << fail << " failed\n";
    return fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// inline docs: '##' lines above a pub fn -> docs/api.md
// ---------------------------------------------------------------------------

std::string extractApiDocs(const Manifest& m) {
    std::ostringstream o;
    o << "## API reference - " << m.name << "\n\n";
    if (!m.description.empty()) o << m.description << "\n\n";
    o << "_This section is regenerated by `kirn doc " << m.name
      << "` from inline `##` doc comments._\n\n";
    std::error_code ec;
    bool anyFn = false;
    std::vector<fs::path> sources;
    for (fs::directory_iterator it("code", ec), end; !ec && it != end;
         it.increment(ec))
        if (!ec && it->is_regular_file(ec) &&
            it->path().extension() == ".kn")
            sources.push_back(it->path());
    std::sort(sources.begin(), sources.end());
    for (const auto& f : sources) {
        std::string src;
        if (!readFile(f.string(), src)) continue;
        std::vector<std::string> lines;
        {
            std::istringstream in(src);
            std::string l;
            while (std::getline(in, l)) lines.push_back(l);
        }
        bool fileHeaded = false;
        std::string pendingDoc;
        for (const auto& line : lines) {
            std::string t = kirn::tomlmini::strip(line);
            if (t.rfind("##", 0) == 0 && t.compare(0, 3, "###") != 0) {
                std::string d = kirn::tomlmini::strip(t.substr(2));
                if (!d.empty()) pendingDoc += d + "\n";
                continue;
            }
            if (t.rfind("pub fn ", 0) == 0) {
                if (!fileHeaded) {
                    o << "## " << lastSegment(f.string()) << "\n\n";
                    fileHeaded = true;
                }
                anyFn = true;
                o << "### `" << t.substr(8) << "`\n\n```kirn\n"
                  << t << "\n```\n\n";
                o << (pendingDoc.empty() ? "_no doc comment_\n" : pendingDoc);
                o << "\n";
                pendingDoc.clear();
                continue;
            }
            // any other statement or blank line detaches the doc block
            if (!pendingDoc.empty() &&
                (t.empty() || t.rfind("##", 0) != 0))
                pendingDoc.clear();
        }
    }
    if (!anyFn) o << "_No public functions found yet. Mark exports with "
                     "`pub fn` and document them with `##` comments._\n";
    return o.str();
}

std::string extractApiDocs(const Manifest& m);

// merge the generated API section into the manifest's docs entry file
// (default docs/index.md), replacing any previous auto-generated block
bool regenerateDocs(const Manifest& m) {
    std::string entry = m.docs.empty() ? "docs/index.md" : m.docs;
    const char* beginMark = "<!-- kirn-docs:start -->";
    const char* endMark = "<!-- kirn-docs:end -->";
    std::string existing;
    readFile(entry, existing);
    size_t start = existing.find(beginMark);
    if (start == std::string::npos) {
        // strip a legacy auto-generated "# API reference" page content
        start = existing.size();
        existing += "\n";
    } else {
        // keep everything before the marker
    }
    size_t end = existing.find(endMark, start);
    std::string head = existing.substr(0, start);
    if (!head.empty() && head.back() != '\n') head += "\n";
    std::string tail =
        end == std::string::npos ? "" : existing.substr(end + strlen(endMark));
    std::ostringstream body;
    body << head << beginMark << "\n" << ::extractApiDocs(m) << endMark << "\n"
         << tail;
    return writeFile(entry, body.str());
}

// ---------------------------------------------------------------------------
// kirn doc — markdown viewer over HTTP
// ---------------------------------------------------------------------------

std::string mdEscape(const std::string& s) {
    std::string o;
    for (char c : s)
        if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '&') o += "&amp;";
        else o += c;
    return o;
}

std::string mdInline(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '<') { o += "&lt;"; continue; }
        if (s[i] == '&') { o += "&amp;"; continue; }
        if (s[i] == '`') {
            size_t j = s.find('`', i + 1);
            if (j != std::string::npos) {
                o += "<code>" + mdEscape(s.substr(i + 1, j - i - 1)) + "</code>";
                i = j;
                continue;
            }
        }
        if (s[i] == '*' && i + 1 < s.size() && s[i + 1] == '*') {
            size_t j = s.find("**", i + 2);
            if (j != std::string::npos) {
                o += "<b>" + mdEscape(s.substr(i + 2, j - i - 2)) + "</b>";
                i = j + 1;
                continue;
            }
        }
        if (s[i] == '_' && i + 1 < s.size()) {
            size_t j = s.find('_', i + 2);
            if (j != std::string::npos && (i == 0 || !isalnum((unsigned char)s[i-1]))) {
                o += "<i>" + mdEscape(s.substr(i + 1, j - i - 1)) + "</i>";
                i = j;
                continue;
            }
        }
        o += s[i];
    }
    return o;
}

[[maybe_unused]] std::string mdToHtml(const std::string& md) {
    std::ostringstream o;
    bool inCode = false, inList = false;
    std::vector<std::string> lines;
    {
        std::istringstream in(md);
        std::string l;
        while (std::getline(in, l)) lines.push_back(l);
    }
    for (const auto& line : lines) {
        std::string t = kirn::tomlmini::strip(line);
        if (t.rfind("```", 0) == 0) {
            if (inList) { o << "</ul>\n"; inList = false; }
            o << (inCode ? "</code></pre>\n" : "<pre><code>");
            inCode = !inCode;
            continue;
        }
        if (inCode) { o << line << "\n"; continue; }
        if (t.empty()) {
            if (inList) { o << "</ul>\n"; inList = false; }
            continue;
        }
        int h = 0;
        while (h < (int)t.size() && t[h] == '#' && h < 6) ++h;
        if (h > 0 && h < (int)t.size() && t[h] == ' ') {
            if (inList) { o << "</ul>\n"; inList = false; }
            o << "<h" << h << ">" << mdInline(t.substr(h + 1)) << "</h" << h
              << ">\n";
            continue;
        }
        if (t == "---") {
            o << "<hr>\n";
            continue;
        }
        if ((t.rfind("- ", 0) == 0) || t.rfind("* ", 0) == 0) {
            if (!inList) { o << "<ul>\n"; inList = true; }
            o << "<li>" << mdInline(t.substr(2)) << "</li>\n";
            continue;
        }
        if (inList) { o << "</ul>\n"; inList = false; }
        o << "<p>" << mdInline(t) << "</p>\n";
    }
    if (inCode) o << "</code></pre>\n";
    if (inList) o << "</ul>\n";
    return o.str();
}

[[maybe_unused]] std::string pageHtml(const std::string& title, const std::string& bodyHtml,
                     const std::string& nav) {
    std::ostringstream o;
    o << "<!doctype html><html><head><meta charset=\"utf-8\">"
      << "<title>" << title << " - kirn docs</title><style>"
      << "body{font-family:Segoe UI,system-ui,sans-serif;margin:0;display:flex}"
      << "nav{width:230px;min-height:100vh;background:#1d2433;color:#cfd8e6;"
      << "padding:18px 14px;box-sizing:border-box}nav a{color:#7fb4ff;"
      << "display:block;margin:6px 0;text-decoration:none}nav b{color:#fff}"
      << "main{padding:26px 34px;max-width:860px}pre{background:#f4f6fa;"
      << "padding:12px;border-radius:6px;overflow:auto}code{background:#eef;"
      << "padding:1px 5px;border-radius:3px}pre code{background:none}"
      << "h1,h2{border-bottom:1px solid #eee;padding-bottom:6px}</style>"
      << "</head><body><nav><b>" << nav << "</b><br>" << "</nav>"
      << "<main>" << bodyHtml << "</main></body></html>";
    return o.str();
}

#ifdef _WIN32
int serveDocs(const fs::path& docsDir, int port, const std::string& libName,
              const std::string& entryFile) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "kirn doc: WSAStartup failed\n";
        return 1;
    }
    SOCKET srv = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    int reuse = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse,
               sizeof reuse);
    if (bind(srv, (sockaddr*)&addr, sizeof addr) != 0 ||
        listen(srv, 8) != 0) {
        std::cerr << "kirn doc: cannot bind port " << port << "\n";
        return 1;
    }

    // nav sidebar: home (docs entry) + every markdown file
    auto navLinks = [&]() {
        std::error_code ec;
        std::ostringstream n;
        n << libName << "<br><a href=\"/\">index</a>";
        for (fs::recursive_directory_iterator it(docsDir, ec), end;
             !ec && it != end; it.increment(ec)) {
            if (ec || it->path().extension() != ".md") continue;
            std::string rel =
                fs::relative(it->path(), docsDir, ec).generic_string();
            if (rel == entryFile) continue;   // already linked as index
            n << "<br><a href=\"/" << rel << "\">"
              << fs::path(rel).stem().string() << "</a>";
        }
        return n.str();
    };

    std::cout << "docs for '" << libName << "' at http://localhost:" << port
              << "/  (Ctrl+C to stop)\n";
    for (;;) {
        SOCKET c = accept(srv, nullptr, nullptr);
        if (c == INVALID_SOCKET) break;
        char req[2048] = {};
        recv(c, req, sizeof req - 1, 0);
        std::string method, pathStr;
        {
            std::istringstream rl(req);
            rl >> method >> pathStr;
        }
        std::string body;
        if (method != "GET") {
            body = "405";
        } else {
            // "/" renders the manifest-declared docs entry (index.md)
            std::string p = pathStr == "/" ? "/" + entryFile : pathStr;
            for (auto& ch : p)
                if (ch == '?') { p.resize(&ch - &p[0]); break; }
            std::string clean = p.substr(1);
            for (auto& ch : clean) if (ch == '\\') ch = '/';
            if (clean.find("..") != std::string::npos) {
                body = "403 forbidden";
            } else {
                fs::path file = docsDir / clean;
                std::string md;
                if (readFile(file.string(), md))
                    body = pageHtml(clean, mdToHtml(md), navLinks());
                else
                    body = "404 not found";
            }
        }
        std::ostringstream resp;
        resp << "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
             << "Content-Length: " << body.size()
             << "\r\nConnection: close\r\n\r\n"
             << body;
        std::string out = resp.str();
        send(c, out.data(), (int)out.size(), 0);
        closesocket(c);
    }
    WSACleanup();
    return 0;
}
#else
int serveDocs(const fs::path&, int, const std::string&,
              const std::string&) {
    std::cerr << "kirn doc: http server not supported on this platform\n";
    return 1;
}
#endif

[[maybe_unused]] int cmdDoc(const std::string& target, int port) {
    // resolve target: dir | installed name
    fs::path libDir(target);
    if (!fs::is_directory(libDir)) {
        fs::path local = fs::path("pats") / target;
        fs::path glob;
        if (!globalPkgDir().empty()) glob = fs::path(globalPkgDir()) / target;
        if (fs::is_directory(local))
            libDir = local;
        else if (!glob.empty() && fs::is_directory(glob))
            libDir = glob;
        else {
            std::cerr << "kirn doc: no project or installed pat '"
                      << target << "'\n";
            return 1;
        }
    }
    // serve/generate with absolute paths (server loop changes no cwd)
    std::error_code lec;
    libDir = fs::weakly_canonical(fs::absolute(libDir), lec);

    Manifest m = readManifest(libDir);
    if (m.name.empty()) m.name = lastSegment(libDir.string());

    // regenerate the API section inside the manifest-declared docs entry
    std::string entryRel = m.docs.empty() ? "docs/index.md" : m.docs;
    for (char& c : entryRel)
        if (c == '\\') c = '/';
    {
        std::string oldPwd = fs::current_path().string();
        std::error_code ec;
        fs::current_path(libDir, ec);
        ::regenerateDocs(m);
        fs::current_path(oldPwd, ec);
    }
    fs::path entryPath = libDir / fs::path(entryRel);
    std::cout << "docs entry: " << entryPath.string() << "\n";
    return serveDocs(entryPath.parent_path(), port, m.name,
                     entryPath.filename().string());
}

// ---------------------------------------------------------------------------
// kirn build — app: standalone bundle (prebuilt runtime + appended sources;
//              native/A-san/cross variants go through the C++ toolchain)
//              pat: type-check all sources + pack distributable .pat
// ---------------------------------------------------------------------------

// resolve a module name to a source file across the given dirs (loader rules)
bool resolveSource(const std::string& dotted,
                   const std::vector<std::string>& dirs, std::string& path,
                   std::string& src) {
    std::string name = dotted;
    if (name.size() > 3 && name.compare(name.size() - 3, 3, ".kn") == 0)
        name.erase(name.size() - 3);   // explicit suffix form
    std::string rel;
    for (char c : name) rel += (c == '.' || c == '/') ? '/' : c;
    rel += ".kn";
    for (const auto& d : dirs) {
        std::string cand = d + "/" + rel;
        if (readFile(cand, src)) {
            path = cand;
            return true;
        }
        std::string pkgDir = d + "/" + rel.substr(0, rel.size() - 3);
        if (!pkgDir.empty() && fs::is_directory(pkgDir)) {
            // package entry: kirn.toml main / code{/pin.kn,/mod.kn} /
            // pin.kn / mod.kn / <dir>.kn / lone *.kn
            Manifest pm = readManifest(pkgDir);
            std::vector<std::string> cands;
            if (!pm.main.empty()) cands.push_back(pm.main);
            cands.push_back("code/pin.kn");
            cands.push_back("code/mod.kn");
            cands.push_back("pin.kn");
            cands.push_back("mod.kn");
            cands.push_back(lastSegment(trimSlashes(pkgDir)) + ".kn");
            for (const auto& rel2 : cands)
                if (readFile((fs::path(pkgDir) / rel2).string(), src)) {
                    path = (fs::path(pkgDir) / rel2).string();
                    return true;
                }
            std::error_code ec;
            std::vector<fs::path> tops;
            for (fs::directory_iterator it(pkgDir, ec), end; !ec && it != end;
                 it.increment(ec))
                if (!ec && it->is_regular_file(ec) &&
                    it->path().extension() == ".kn")
                    tops.push_back(it->path());
            if (tops.size() == 1 && readFile(tops[0].string(), src)) {
                path = tops[0].string();
                return true;
            }
        }
    }
    return false;
}

void collectImports(const std::string& path, const std::string& src,
                    std::vector<std::string>& names) {
    kirn::DiagEngine diags;
    auto toks = kirn::Lexer(src, path, diags).lexAll();
    if (diags.errorCount()) return;
    auto body = kirn::Parser(toks, diags).parseProgram();
    for (const auto& s : body)
        if (s->kind == kirn::ast::StKind::Import &&
            !s->moduleName.empty())
            names.push_back(s->moduleName);
}

void collectForeignImports(const std::string& path, const std::string& src,
                           std::vector<std::pair<std::string, std::string>>& out) {
    kirn::DiagEngine diags;
    auto toks = kirn::Lexer(src, path, diags).lexAll();
    if (diags.errorCount()) return;
    auto body = kirn::Parser(toks, diags).parseProgram();
    for (const auto& s : body) {
        if (s->kind != kirn::ast::StKind::Import || !s->foreignImport ||
            s->foreignEmbed || s->foreignLang.empty() || s->moduleName.empty())
            continue;
        out.emplace_back(s->foreignLang, s->moduleName);
    }
}

void embedForeignSource(const std::string& language, const std::string& module,
                        const std::vector<std::string>& dirs,
                        std::map<std::string, std::string>& embedded) {
    std::string rel;
    for (char c : module) rel += (c == '.' || c == '/') ? '/' : c;
    const std::string ext = language == "cpp" ? ".cpp" : language == "rust" ? ".rs" :
                            language == "go" ? ".go" : language == "python" ? ".py" :
                            language == "ruby" ? ".rb" : ".c";
    for (const auto& dir : dirs) {
        fs::path source = fs::path(dir) / rel;
        source += ext;
        std::string foreignText;
        if (!fs::is_regular_file(source) || !readFile(source.string(), foreignText)) continue;
        std::string foreignKey = "@ffi/" + language + "/" + rel;
        embedded[foreignKey] = std::move(foreignText);
        return;
    }
}

std::string cppRawLiteral(const std::string& s) {
    return "R\"KIRN(" + s + ")KIRN\"";
}

// match the runtime the prebuilt kirn_interp.lib was compiled with
// (read CMAKE_BUILD_TYPE from the build tree next to our executable;
//  CMake's default MSVC runtime is /MD release, /MDd debug)
std::string detectRuntimeFlags(const std::string& binRoot) {
    std::string cache;
    if (!readFile(binRoot + "/CMakeCache.txt", cache)) return "/MD /O2";
    std::istringstream in(cache);
    std::string line;
    while (std::getline(in, line))
        if (line.rfind("CMAKE_BUILD_TYPE:", 0) == 0) {
            std::string v = line.substr(line.find('=') + 1);
            for (char& c : v) c = (char)tolower((unsigned char)c);
            if (v.find("debug") != std::string::npos) return "/MDd /Od";
            return "/MD /O2";
        }
    return "/MD /O2";
}

// ---- build options ---------------------------------------------------------
// Output layout is cargo-flavored but Kirn-named:
//   build/<profile>/<target>/...      profile: debug | release
// Targets: <os>-<arch>, os in {windows,linux,darwin}, arch in {amd64,arm64}


std::string hostTarget() {
#if defined(_WIN32)
    std::string os = "windows";
#elif defined(__APPLE__)
    std::string os = "darwin";
#elif defined(__linux__)
    std::string os = "linux";
#else
    std::string os = "unknown";
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
    std::string arch = "arm64";
#else
    std::string arch = "amd64";
#endif
    return os + "-" + arch;
}

// ---- target matrix (Go's GOOS/GOARCH model) ---------------------------------
// Like `go tool dist list`, this table is the source of truth for what can be
// built. Each entry knows its binary suffix and which cross C++ toolchains can
// produce it; users override via KIRN_CXX_<TARGET> (e.g. KIRN_CXX_LINUX_AMD64).

const std::vector<TargetInfo>& targetMatrix() {
    static const std::vector<TargetInfo> kTargets = {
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
    return kTargets;
}

const TargetInfo* findTarget(const std::string& t) {
    for (const auto& ti : targetMatrix())
        if (t == ti.triple) return &ti;
    return nullptr;
}

bool validTarget(const std::string& t) { return findTarget(t) != nullptr; }

bool toolchainWorks(const std::string& cxx) {
    std::string probe =
        "cd . && \"" + cxx + "\" --version >" + shellNullDevice() + " 2>" + shellNullDevice();
    return std::system(probe.c_str()) == 0;
}

// CC_FOR_<GOOS>_<GOARCH>-style override: KIRN_CXX_<TRIPLE>, then PATH probing
std::string resolveCrossCxx(const TargetInfo* ti) {
    std::string envName = "KIRN_CXX_";
    for (const char* p = ti->triple; *p; ++p)
        envName += (*p == '-') ? '_' : (char)toupper((unsigned char)*p);
    if (const char* env = std::getenv(envName.c_str())) {
        if (toolchainWorks(env)) return env;
        std::cerr << "kirn build: warning[W9007]: $" << envName << "=" << env
                  << " is not runnable, probing PATH\n";
    }
    if (const char* any = std::getenv("KIRN_CXX"))
        if (toolchainWorks(any)) return any;
    for (const auto& cand : ti->cxxCandidates)
        if (toolchainWorks(cand)) return cand;
    return "";
}

// Phase 8: KIRN_LIBS was renamed to KIRN_PATS and is a hard cut. Do not list
// variables whose spelling did not change: warning about KIRN_VERBOSE while it
// is actively being used makes a valid verbose build look like a stale-env
// failure and breaks the positive/negative logging contract.
void warnLegacyEnv() {
    const char* const legacy[] = {"KIRN_LIBS"};
    const char* const now[] = {"KIRN_PATS"};
    std::string found;
    for (size_t i = 0; i < sizeof(legacy) / sizeof(legacy[0]); ++i)
        if (std::getenv(legacy[i])) {
            if (!found.empty()) found += ", ";
            found += std::string(legacy[i]) + " -> " + now[i];
        }
    // per-target compiler override: KIRN_CXX_<TRIPLE> (e.g. KIRN_CXX_LINUX_AMD64)
    for (const auto& ti : targetMatrix()) {
        std::string old = "KIRN_CXX_";
        for (const char* p = ti.triple; *p; ++p)
            old += (*p == '-') ? '_' : (char)toupper((unsigned char)*p);
        if (std::getenv(old.c_str())) {
            if (!found.empty()) found += ", ";
            found += old + " -> KIRN_CXX_<TRIPLE>";
        }
    }
    if (!found.empty())
        std::cerr << "warning[W9008]: " << found
                  << " are no longer supported; use the KIRN_* names\n";
}

// Find the MSVC cl.exe the host build uses (KIRN_CL -> PATH `where cl`).
// Empty string means no MSVC toolchain is reachable.
std::string resolveHostCl() {
    if (const char* env = std::getenv("KIRN_CL"))
        if (*env) return env;
#ifdef _WIN32
    // PATH probe: `where cl` returns zero if found; on POSIX `nul` is not the
    // null device, so probing would litter a stray `nul` file and can never
    // locate cl.exe anyway.
    if (std::system("where cl >nul 2>nul") == 0) return "cl";
#endif
    return "";
}

// Directories under src/ that are part of the compiler toolchain, not part of
// the language runtime the launcher interprets code with.
//
// This list must be maintained, not derived. The driver used to live in
// tools/kirn.cpp so the sweep below never saw it; extracting it to
// src/driver/ silently added 3400 lines of build plumbing to every warmup of
// `kirnrt` and to every cross build. The same trap is waiting for the staged
// modules this plan adds -- src/prepro/, src/hir/, src/mir/ and above all
// src/backends/llvm/ would be swept in too, and from Phase 4 on that would make
// every launcher build require LLVM headers and libraries.
const char* const kNonRuntimeDirs[] = {
    "driver",  // the compiler driver: build plumbing, packaging, docs server
    // The interpreter preprocesses imported module sources at runtime, so the
    // preprocessor is part of every standalone runner.  Keep compiler-only
    // HIR/MIR/LLVM stages out of the launcher, but do not omit this runtime
    // dependency (otherwise bundled imports fail to link).
    "hir",     // phase 3
    "mir",     // phase 3
    "backends" // phase 4: LLVM codegen, plus its external dependency
};

bool isRuntimeSourceDir(const std::string& relative) {
    for (const char* skip : kNonRuntimeDirs)
        if (relative == skip) return false;
    return true;
}

// every runtime source needed to build a self-contained launcher from scratch
std::vector<std::string> collectRuntimeSources(const std::string& srcRoot) {
    std::vector<std::string> out;
    std::error_code ec;
    const fs::path root(srcRoot);
    for (fs::recursive_directory_iterator it(srcRoot, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec) || it->path().extension() != ".cpp") continue;
        // Skip anything under a toolchain-only directory, keyed on the path
        // RELATIVE to src/ so an absolute srcRoot still matches.
        fs::path rel = fs::relative(it->path(), root, ec);
        if (ec) continue;
        std::string relGen = rel.generic_string();
        size_t slash = relGen.find('/');
        if (slash != std::string::npos && !isRuntimeSourceDir(relGen.substr(0, slash)))
            continue;
        out.push_back(it->path().generic_string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------- bundled standalone binaries (P1) -------------------------
// `kirn build` (host, plain flags) and app installs used to recompile the whole
// C++ runtime with g++/cl per app. Now a prebuilt interpreter "runner"
// (tools/runner.cpp) is cached next to the driver and the app's sources are
// appended as a KIRNBUNDLE/1 payload - a real native executable, zero C++
// toolchain at user time, mirroring the `go build`/`go install` contract.

std::string hostExeSuffix() {
#if defined(_WIN32)
    return ".exe";
#else
    return "";
#endif
}

// Serialize the KIRNBUNDLE tail: a @meta section, the entry section, then one
// section per imported module. The runner (tools/runner.cpp) parses it back.
std::string bundleTail(const std::string& name, const std::string& version,
                       const std::string& target, const std::string& entry,
                       const std::string& entrySrc,
                       const std::map<std::string, std::string>& embedded) {
    return kirn::payload::bundleTail(name, version, target, entry, entrySrc,
                                     embedded);
}

// copy the runner to out, append the payload, make it executable
bool bundleBinary(const std::string& runner, const fs::path& out,
                  const std::string& payload, std::string& err) {
    std::error_code ec;
    fs::copy(runner, out, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        err = "copy runner: " + ec.message();
        return false;
    }
    {
        std::ofstream f(out, std::ios::binary | std::ios::app);
        if (!f) {
            err = "cannot append payload to " + out.string();
            return false;
        }
        f << payload;
    }
#if !defined(_WIN32)
    fs::permissions(out, fs::perms::owner_exec | fs::perms::group_exec |
                             fs::perms::others_exec,
                    fs::perm_options::add, ec);
#endif
    return true;
}

// Locate the cached interpreter runner, building it once if missing (lazy
// warmup). KIRN_RT overrides the cache path. Steady-state builds never call a
// C++ toolchain - only the driver's own tool build ever does.
std::string ensureRunner() {
    const char* ov = std::getenv("KIRN_RT");
    if (ov && *ov && fs::is_regular_file(ov)) return ov;

    std::string binDir = selfExeDir();
    std::string cached =
        (fs::path(binDir) / "kirnrt").generic_string() + hostExeSuffix();
    if (fs::is_regular_file(cached)) return cached;

    const std::string root = resourceRoot();
    const std::string srcRoot = (fs::path(root) / "src").generic_string();
    const std::string runnerCpp =
        (fs::path(root) / "tools" / "runner.cpp").generic_string();
    auto srcs = collectRuntimeSources(srcRoot);
    if (srcs.empty() || !fs::is_regular_file(runnerCpp)) {
        std::cerr << "kirnrt: runtime sources not found at " << srcRoot
                  << "\n";
        return "";
    }
    std::string cmd;
#if defined(_WIN32)
    std::string cxx = std::getenv("KIRN_CL") && *std::getenv("KIRN_CL")
                          ? std::getenv("KIRN_CL")
                          : resolveHostCl();
    if (cxx.empty()) {
        std::cerr << "kirnrt: no MSVC toolchain to warm up the runner\n";
        return "";
    }
    // compile runner.cpp against the prebuilt interpreter lib (ci-tested path)
    cmd = "cd . && \"" + cxx + "\" /nologo /EHsc " +
          detectRuntimeFlags(binDir) + " /std:c++20 /I\"" + srcRoot +
          "\" \"" + runnerCpp + "\" /Fe:" + cached + " /link /LIBPATH:\"" +
          binDir + "\" kirn_interp.lib";
#else
    std::string cxx = std::getenv("KIRN_CXX") && *std::getenv("KIRN_CXX")
                          ? std::getenv("KIRN_CXX")
                          : "g++";
    std::ostringstream r;
    r << "-std=c++20 -D_CRT_SECURE_NO_WARNINGS -O1 -w -I\"" << srcRoot
      << "\" -o \"" << cached << "\" \"" << runnerCpp << "\"";
    for (const auto& s : srcs) r << " \"" << s << "\"";
    // The runtime library is also used by the cold runner.  CMake carries
    // these imported targets for kirn_interp, but the lazy standalone build
    // has its own command line and must carry the same transitive contract.
    r << " -lcrypto -lz -lsqlite3 -ldl";
    writeFile((fs::path(binDir) / "kirnrt.rsp").generic_string(), r.str());
    cmd = "cd . && \"" + cxx + "\" @\"" +
          (fs::path(binDir) / "kirnrt.rsp").generic_string() + "\"";
#endif
    std::cout << "warming up interpreter runtime " << cached
              << " (first use only)\n";
    if (std::getenv("KIRN_VERBOSE")) std::cerr << "[cmd] " << cmd << "\n";
    int rc = std::system(cmd.c_str());
    return rc == 0 && fs::is_regular_file(cached) ? cached : "";
}

// resolve module sources transitively from the entry file
bool gatherEmbedded(const std::string& entry, const std::string& mainSrc,
                    std::map<std::string, std::string>& embedded,
                    const std::vector<std::string>& extraDirs) {
    // One resolver, shared with `kirn run` (phase 0 section 5.2). Before this,
    // bundling kept its own hand-rolled list that read NEITHER $KIRN_PATS nor
    // $KIRN_STDLIB and never looked next to the entry file, so a program that
    // `kirn run` executed correctly produced a bundle missing the module and
    // panicked `unknown module` with exit 70 -- silently, after exit 0.
    std::vector<std::string> dirs = extraDirs;
    for (const auto& d : libDirsFor(entry)) dirs.push_back(d);
    // Project-layout conventions. These stay because callers rely on them:
    // installOne chdir()s to the install destination and hands us the tool's
    // stdlib via extraDirs precisely because CWD-relative probing is what it
    // wants, and a project keeps its modules in ./code with pats in ./pats.
    dirs.push_back("code");
    dirs.push_back("pats");
    if (!globalPkgDir().empty()) {
        dirs.push_back(globalPkgDir());
    }
    dirs.push_back("../stdlib");
    dirs.push_back("../../stdlib");
    // De-duplicate, keeping the FIRST occurrence so precedence stays exactly
    // what the list above reads as: caller-supplied, then the shared resolver
    // (env override, then entry-relative), then project conventions.
    {
        std::set<std::string> seenDir;
        std::vector<std::string> uniq;
        for (const auto& d : dirs)
            if (seenDir.insert(d).second) uniq.push_back(d);
        dirs.swap(uniq);
    }

    std::set<std::string> seen;
    std::vector<std::pair<std::string, std::string>> queue;
    {
        std::vector<std::string> names;
        collectImports(entry, mainSrc, names);
        for (const auto& n : names) queue.push_back({n, ""});
        std::vector<std::pair<std::string, std::string>> foreignImports;
        collectForeignImports(entry, mainSrc, foreignImports);
        for (const auto& [language, module] : foreignImports) {
            embedForeignSource(language, module, dirs, embedded);
        }
    }
    while (!queue.empty()) {
        auto [nameRaw, _] = queue.back();
        queue.pop_back();
        // normalize exactly like Interpreter::loadModuleFile: drop an
        // explicit ".kn" suffix FIRST, then '.'/'/' -> '/'
        std::string name = nameRaw;
        if (name.size() > 3 && name.compare(name.size() - 3, 3, ".kn") == 0)
            name.erase(name.size() - 3);
        std::string key;
        for (char c : name) key += (c == '.' || c == '/') ? '/' : c;
        if (seen.count(key)) continue;
        seen.insert(key);
        std::string p, s;
        if (!resolveSource(name, dirs, p, s)) continue;   // native stub etc.
        embedded[key] = s;
        std::vector<std::pair<std::string, std::string>> foreignImports;
        collectForeignImports(p, s, foreignImports);
        for (const auto& [language, module] : foreignImports)
            embedForeignSource(language, module, dirs, embedded);
        std::vector<std::string> names;
        collectImports(p, s, names);
        for (const auto& n : names) queue.push_back({n, ""});
    }
    return true;
}

// ---- -S: human-readable pseudo-assembly listing -----------------------------
// KIRN-SASM v1: a linear, labeled listing derived from the AST. Great for
// reading what your program does; not (yet) an executable ISA.

struct SasmEmitter {
    std::ostringstream out;
    int nextLabel = 0;
    std::vector<std::pair<std::string, std::string>> loopLabels;   // brk, cont

    // compact printable form of a Type node
    static std::string tyName(const kirn::ast::Type* t) {
        if (!t) return "<type>";
        switch (t->kind) {
            case kirn::ast::TyKind::Name:
                return t->name +
                       (t->generics.empty()
                            ? ""
                            : "[" + std::to_string(t->generics.size()) + "]");
            case kirn::ast::TyKind::Pointer:
                return "*" + tyName(t->inner.get());
            case kirn::ast::TyKind::Ref:
                return (t->refMut ? "&mut " : "&") + tyName(t->inner.get());
            case kirn::ast::TyKind::Optional:
                return tyName(t->inner.get()) + "?";
            case kirn::ast::TyKind::Fn:
                return "fn[" + std::to_string(t->params.size()) + " args]";
            case kirn::ast::TyKind::Tuple:
                return "(" + std::to_string(t->params.size()) + ")";
            case kirn::ast::TyKind::TypeOf:
                return "typeof(...)";
        }
        return "<type>";
    }

    std::string nl(const std::string& s) { return "    " + s + "\n"; }
    std::string quote(const std::string& s) {
        return kirn::tomlmini::quote(s);
    }
    void expr(const kirn::ast::Expr& e) {
        using ET = kirn::ast::ExKind;
        switch (e.kind) {
            case ET::Int: out << nl("PUSH_INT " + e.text); break;
            case ET::Float: out << nl("PUSH_FLOAT " + e.text); break;
            case ET::Str: out << nl("PUSH_STR " + quote(e.text)); break;
            case ET::CharLit: out << nl("PUSH_CHAR " + quote(e.text)); break;
            case ET::Ident: out << nl("LOAD " + e.text); break;
            case ET::Unary:
                expr(*e.rhs);
                out << nl("UNOP " + e.op);
                break;
            case ET::Binary:
                expr(*e.lhs);
                expr(*e.rhs);
                out << nl("BINOP " + e.op);
                break;
            case ET::Call: {
                for (const auto& a : e.args) expr(*a.value);
                if (e.lhs && e.lhs->kind == ET::Ident)
                    out << nl("CALL " + e.lhs->text + " " +
                              std::to_string(e.args.size()));
                else {
                    expr(*e.lhs);
                    out << nl("CALL_INDIRECT " +
                              std::to_string(e.args.size()));
                }
                break;
            }
            case ET::Index:
                expr(*e.lhs);
                expr(*e.rhs);
                out << nl("INDEX_GET");
                break;
            case ET::Slice:
                expr(*e.lhs);
                if (e.cond) expr(*e.cond);   // step slot
                out << nl("SLICE_GET");
                break;
            case ET::Member:
                expr(*e.lhs);
                out << nl("MEMBER ." + e.text +
                          (e.nilSafe ? " (nil-safe)" : ""));
                break;
            case ET::Try:
                expr(*e.lhs);
                out << nl("TRY_PROPAGATE");
                break;
            case ET::Cond: {   // c ? a : b
                int lElse = nextLabel++, lEnd = nextLabel++;
                expr(*e.cond);
                out << nl("JMP_FALSE L" + std::to_string(lElse));
                expr(*e.lhs);
                out << nl("JMP L" + std::to_string(lEnd));
                out << "L" + std::to_string(lElse) + ":\n";
                expr(*e.rhs);
                out << "L" + std::to_string(lEnd) + ":\n";
                break;
            }
            case ET::Lambda: {
                out << nl("CLOSURE (" + std::to_string(
                                          e.lambdaParams.size()) +
                          " params)");
                break;
            }
            case ET::List:
            case ET::Set:
            case ET::Tuple:
                for (const auto& el : e.elems) expr(*el);
                out << nl(e.kind == ET::List ? "PACK_LIST "
                           : e.kind == ET::Set ? "PACK_SET "
                                               : "PACK_TUPLE ") <<
                    "[" << std::to_string(e.elems.size()) << "]";
                out << "\n";
                break;
            case ET::Dict:
                for (const auto& [k, v] : e.pairs) {
                    expr(*k);
                    expr(*v);
                }
                out << nl("PACK_DICT [" + std::to_string(e.pairs.size()) +
                          "]");
                break;
            case ET::FString:
                for (const auto& p : e.parts) {
                    if (p.isExpr && p.expr)
                        expr(*p.expr);
                    else
                        out << nl("PUSH_STR " + quote(p.text));
                }
                out << nl("FSTRING_BUILD [" +
                          std::to_string(e.parts.size()) + "]");
                break;
            case ET::ListComp:
            case ET::Generator:
            case ET::DictComp:
            case ET::SetComp:
                out << nl("; comprehension elided");
                break;
            case ET::Spread:
                expr(*e.lhs);
                out << nl(e.doubleStar ? "SPREAD_DICT" : "SPREAD_LIST");
                break;
            case ET::SafeIndex:
                expr(*e.lhs);
                expr(*e.rhs);
                out << nl("SAFE_INDEX_GET");
                break;
            case ET::SafeCall:
                expr(*e.lhs);
                for (const auto& a : e.args) expr(*a.value);
                out << nl("SAFE_CALL [" + std::to_string(e.args.size()) + "]");
                break;
            case ET::New:
                for (const auto& a : e.args) expr(*a.value);
                out << nl("NEW " + tyName(e.newType.get()));
                break;
            case ET::Cast:
                expr(*e.lhs);
                out << nl("CAST " + tyName(e.newType.get()));
                break;
            default:
                // Statement-level forms (AssignExpr/Pipe/Coalesce/Topic/Match/
                // Comptime) have no bytecode opcode here; the dumper ignores
                // them rather than emitting a misleading line.
                break;
        }
    }

    void stmts(const std::vector<kirn::ast::StmtP>& body, int depth);

    void stmt(const kirn::ast::Stmt& s, int depth) {
        using ST = kirn::ast::StKind;
        std::string ind(depth * 2, ' ');
        switch (s.kind) {
            case ST::FuncDef: {
                out << ind << ".func " << s.name << " argc="
                    << std::to_string(s.params.size()) << "\n";
                stmts(s.body, depth + 1);
                out << ind << ".endfunc\n";
                break;
            }
            case ST::StructDef:
                out << ind << "; struct " << s.name << "\n";
                break;
            case ST::EnumDef:
                out << ind << "; enum " << s.name << "\n";
                break;
            case ST::TraitDef:
                out << ind << "; trait " << s.name << "\n";
                break;
            case ST::ImplDef:
                out << ind << "; impl " << s.name << "\n";
                stmts(s.body, depth + 1);
                break;
            case ST::ConstDecl:
            case ST::VarDecl:
                if (s.value) expr(*s.value);
                out << nl(std::string(s.kind == ST::VarDecl ? "STORE_MUT "
                                                            : "STORE") +
                          (s.target && s.target->kind == kirn::ast::ExKind::Ident
                               ? s.target->text
                               : "<pat>"));
                break;
            case ST::ExprStmt:
                for (const auto& x : s.exprs) {
                    expr(*x);
                    out << nl("POP_DISCARD");
                }
                break;
            case ST::Assign: {
                size_t nT = s.exprs.size() / 2;
                for (size_t i = 0; i < nT; ++i) {
                    const auto& val = s.exprs[nT + i];
                    const auto& tgt = s.exprs[i];
                    if (val) expr(*val);
                    if (tgt && tgt->kind == kirn::ast::ExKind::Ident)
                        out << nl("STORE " + tgt->text);
                    else if (tgt && tgt->kind == kirn::ast::ExKind::Index) {
                        expr(*tgt->lhs);
                        expr(*tgt->rhs);
                        out << nl("INDEX_SET");
                    } else if (tgt)
                        out << nl("STORE <complex>");
                }
                break;
            }
            case ST::AugAssign: {
                if (!s.exprs.empty()) {
                    const auto& tgt = s.exprs[0];
                    if (tgt && tgt->kind == kirn::ast::ExKind::Ident) {
                        out << nl("LOAD " + tgt->text);
                        if (s.exprs.size() > 1) expr(*s.exprs.back());
                        out << nl("BINOP " + s.augOp);
                        out << nl("STORE " + tgt->text);
                    }
                }
                break;
            }
            case ST::Return:
                if (!s.exprs.empty()) expr(*s.exprs[0]);
                out << nl("RET");
                break;
            case ST::Raise:
                if (!s.exprs.empty()) expr(*s.exprs[0]);
                out << nl("RAISE");
                break;
            case ST::Break:
                if (!loopLabels.empty())
                    out << nl("JMP " + loopLabels.back().first);
                break;
            case ST::Continue:
                if (!loopLabels.empty())
                    out << nl("JMP " + loopLabels.back().second);
                break;
            case ST::Defer:
                out << ind << "; defer\n";
                if (!s.exprs.empty()) expr(*s.exprs[0]);
                break;
            case ST::If: {
                int lElse = nextLabel++, lEnd = nextLabel++;
                if (!s.exprs.empty()) expr(*s.exprs[0]);   // condition
                out << nl("JMP_FALSE L" + std::to_string(lElse));
                stmts(s.body, depth);
                out << nl("JMP L" + std::to_string(lEnd));
                out << ind << "L" + std::to_string(lElse) + ":\n";
                // elif chains are nested If statements in elseBody
                if (!s.elseBody.empty()) stmts(s.elseBody, depth);
                out << ind << "L" + std::to_string(lEnd) + ":\n";
                break;
            }
            case ST::While: {
                int lTop = nextLabel++, lEnd = nextLabel++;
                const std::string brk = "L" + std::to_string(lEnd),
                                  cont = "L" + std::to_string(lTop);
                out << ind << "L" + std::to_string(lTop) + ":\n";
                if (!s.exprs.empty()) expr(*s.exprs[0]);   // condition
                out << nl("JMP_FALSE " + brk);
                loopLabels.push_back({brk, cont});
                stmts(s.body, depth);
                loopLabels.pop_back();
                out << nl("JMP " + cont);
                out << ind << brk + ":\n";
                break;
            }
            case ST::For: {
                int lTop = nextLabel++, lEnd = nextLabel++;
                const std::string brk = "L" + std::to_string(lEnd),
                                  cont = "L" + std::to_string(lTop);
                if (!s.exprs.empty()) expr(*s.exprs[0]);   // iterable
                out << nl("ITER_NEW");
                out << ind << "L" + std::to_string(lTop) + ":\n";
                out << nl("ITER_NEXT");
                out << nl("JMP_FALSE " + brk);
                out << nl("BIND_ITER_ITEM");
                loopLabels.push_back({brk, cont});
                stmts(s.body, depth);
                loopLabels.pop_back();
                out << nl("JMP " + cont);
                out << ind << brk + ":\n";
                break;
            }
            case ST::Match: {
                out << ind << "; match arms: " +
                           std::to_string(s.arms.size()) + "\n";
                for (const auto& arm : s.arms) {
                    out << ind << ".arm\n";
                    if (arm.guard) expr(*arm.guard);
                    stmts(arm.body, depth + 1);
                }
                break;
            }
            case ST::Select:
                out << ind << "; select (" + std::to_string(s.selArms.size()) +
                           " arms)\n";
                break;
            case ST::Unsafe:
                stmts(s.body, depth);
                break;
            case ST::Spawn:
                if (!s.exprs.empty()) expr(*s.exprs[0]);
                out << nl("SPAWN");
                break;
            case ST::Import:
                out << ind << "; import " << s.moduleName << "\n";
                break;
            case ST::Export:
                out << ind << "; export\n";
                break;
            case ST::Pass:
                out << nl("NOP");
                break;
            default:
                // Statement forms the bytecode dumper does not model are
                // skipped rather than printed as an empty line.
                break;
        }
    }
};

void SasmEmitter::stmts(const std::vector<kirn::ast::StmtP>& body, int depth) {
    for (const auto& st : body)
        if (st) stmt(*st, depth);
}

std::string emitSasm(const std::string& srcPath,
                     const std::vector<kirn::ast::StmtP>& body) {
    SasmEmitter em;
    em.out << "; KIRN-SASM v1 - pseudo-assembly listing (generated by `kirn"
              " build -S`)\n"
           << "; source: " << srcPath << "\n"
           << "; this is a readable IR dump, not machine code\n\n";
    em.stmts(body, 0);
    return em.out.str();
}

// Core build pipeline shared by project mode (kirn.toml) and single-file
// mode (`kirn build main.kn`): type-check, then emit sasm / self-contained
// launcher and compile it with the best available pipeline.
int buildProgram(const std::string& name, const std::string& version,
                 const std::string& entry, const std::string& mainSrc,
                 const std::map<std::string, std::string>& embedded,
                 BuildOpts& opts) {
    const std::string profile = opts.release ? "release" : "debug";
    const fs::path outDir = fs::path("build") / profile / opts.target;
    std::error_code ec;
    fs::create_directories(outDir, ec);

    // Go-style decision point: a cross GNU toolchain produces a real native
    // static binary for non-host targets; without one the build hard-fails
    // (the old portable .cob bundle fallback was removed).
    const bool isHost = opts.target == hostTarget();
    const TargetInfo* ti = findTarget(opts.target);
    std::string crossCxx = ti ? ::resolveCrossCxx(ti) : "";
    // -O objects need the MSVC host toolchain; keep that path reachable.
    if (!isHost && opts.obj) crossCxx = "";

    if (opts.sasm) {
        // One frontEnd() call, not two (phase 0 §5.3). This used to call
        // frontEnd() for its diagnostics and throw the result away, then lex and
        // parse the same source a second time to get an AST to print. frontEnd
        // already returns Parser(...).parseProgram(), so its result is the AST we
        // want; the re-parse could only ever fail if the first pass had already
        // returned, making its error branch unreachable.
        std::vector<kirn::ast::StmtP> parsed;
        {
            kirn::DiagEngine diags;
            parsed = frontEnd(entry, mainSrc, diags);
            if (diags.errorCount()) {
                printDiags(entry, diags);
                return 65;
            }
        }
        const std::string out =
            opts.outPath.empty()
                ? (outDir / (name + ".sasm")).generic_string()
                : opts.outPath;
        writeFile(out, emitSasm(entry, parsed));
        std::cout << "wrote assembly listing " << out << "\n";
        return 0;
    }

    if (!isHost && crossCxx.empty()) {
        // No cross toolchain for this target: no portable .cob bundle exists
        // anymore (bytecode bundles were removed), so this is a hard failure.
        std::string envName = "KIRN_CXX_";
        for (char c : opts.target)
            envName +=
                (c == '-') ? '_' : (char)toupper((unsigned char)c);
        std::cerr << "kirn build: no cross toolchain for '" << opts.target
                  << "'\n  install e.g. llvm-mingw / aarch64-linux-gnu-g++"
                  << " or set " << envName << "=<path-to-g++>\n";
        return 1;
    }

    // Generated launchers and the prebuilt runtime both consume raw source.
    // Refuse macro-bearing inputs before either backend can ship an artifact
    // that parses differently from `kirn run`.
    auto usesMacros = [](const std::string& src, const std::string& path) {
        kirn::DiagEngine d;
        auto t = kirn::Lexer(src, path, d).lexAll();
        return !d.errorCount() && kirn::prepro::hasDirective(t);
    };
    {
        bool macros = usesMacros(mainSrc, entry);
        std::string where = entry;
        for (const auto& [modName, src] : embedded) {
            if (macros) break;
            if (usesMacros(src, modName)) {
                macros = true;
                where = modName;
            }
        }
        if (macros) {
            std::cerr << "kirn build: '" << where
                      << "' uses preprocessor macros, which a built "
                         "launcher cannot run yet\n"
                      << "  use `kirn run`; compile-time macro expansion in "
                         "artifacts is not supported\n";
            return 65;
        }
    }

    // ---- P1 bundled build: an explicit runtime backend -------------------
    // Host builds with plain flags copy the prebuilt interpreter runner and
    // append the app's sources as a KIRNBUNDLE/1 payload (see tools/runner.cpp),
    // mirroring `go build`. The launcher/native pipelines below stay for
    // --sasm / -O / --native / --asan / cross (foreign) targets.
    if (opts.runtimeBackend && !opts.staticLink && isHost && !opts.obj && !opts.native_ && !opts.asan &&
        !opts.compileOnly && !opts.emitAsm && !opts.dryRun) {
        // Type-check before bundling (plan section 5.6). This branch used to
        // bundle unconditionally, so `kirn build` returned 0 and shipped an
        // executable for a program that `kirn run` rejects with 65 -- the
        // failure only surfaced when the binary was run. frontEnd is the same
        // lex+parse+check the -S branch above uses, and it is safe for
        // multi-file programs: the checker treats unresolved imports as
        // unknowns, which is why `kirn run` already checks the entry alone.
        {
              kirn::DiagEngine buildDiags;
              frontEnd(entry, mainSrc, buildDiags);
              if (buildDiags.errorCount()) {
                  printDiags(entry, buildDiags);
                  return 65;
              }
          }
        const std::string outName =
            !opts.outPath.empty()
                ? opts.outPath
                : !opts.defaultOut.empty()
                      ? opts.defaultOut + hostExeSuffix()
                      : (outDir / (name + (ti ? ti->exeExt : "")))
                            .generic_string();
        {
            fs::path op(outName);
            if (op.has_parent_path())
                fs::create_directories(op.parent_path());
        }
        std::string runner = ensureRunner();
        if (runner.empty()) {
            std::cerr << "kirn build: bundled build needs the interpreter "
                         "runner\n"
                      << "  set KIRN_RT to a prebuilt one, or run a first "
                         "build on a host with a C++ toolchain\n";
            return 1;
        }
        std::string err;
        if (!bundleBinary(runner, outName,
                          bundleTail(name, version, opts.target, entry,
                                     mainSrc, embedded),
                          err)) {
            std::cerr << "kirn build: " << err << "\n";
            return 1;
        }
        std::cout << "bundled " << outName
                  << " (prebuilt runtime, no toolchain)\n";
        return 0;
    }

    // Release AOT builds opportunistically use the existing native lowering.
    // It is a safe subset: unsupported functions remain on the interpreter
    // path, while scalar entry points avoid paying VM dispatch overhead.
    // `--native` keeps the same behavior for debug builds.
    const bool lowerNative = opts.native_ || opts.release;
    std::unique_ptr<kirn::sema::Checker> natChk;
    kirn::DiagEngine natDiags;
    std::vector<kirn::ast::StmtP> natBody;
    if (lowerNative) {
        auto toks = kirn::Lexer(mainSrc, entry, natDiags).lexAll();
        natBody = kirn::Parser(toks, natDiags).parseProgram();
        // Native lowering needs the typed declarations from foreign sidecars
        // in the same analysis unit as the entry function.  The normal
        // interpreter discovers these declarations while loading the foreign
        // module; the AOT analyzer must see them before it decides whether a
        // call can use the direct C ABI.
        std::set<std::string> foreignSidecars;
        std::vector<std::pair<std::string, std::string>> foreignImports;
        collectForeignImports(entry, mainSrc, foreignImports);
        for (const auto& [_, src] : embedded)
            collectForeignImports(_, src, foreignImports);
        for (const auto& [language, module] : foreignImports) {
            if (language != "c" && language != "cpp" && language != "rust" &&
                language != "go") continue;
            std::string rel;
            for (char c : module) rel += (c == '.' || c == '/') ? '/' : c;
            foreignSidecars.insert(rel);
        }
        for (const auto& rel : foreignSidecars) {
            auto it = embedded.find(rel);
            if (it == embedded.end()) continue;
            kirn::DiagEngine sideDiags;
            auto sideToks = kirn::Lexer(it->second, rel + ".kn", sideDiags).lexAll();
            if (sideDiags.errorCount()) continue;
            auto sideBody = kirn::Parser(sideToks, sideDiags).parseProgram();
            for (auto& statement : sideBody)
                if (statement->kind == kirn::ast::StKind::FuncDef && statement->externDef)
                    natBody.push_back(std::move(statement));
        }
        // The normal checker resolves a foreign import's sidecar itself.  In
        // this private AOT analysis unit the sidecar declarations are appended
        // explicitly, so discard the import nodes to avoid reporting their
        // declarations as duplicate definitions.
        if (!foreignSidecars.empty()) {
            std::vector<kirn::ast::StmtP> filtered;
            for (auto& statement : natBody)
                if (statement->kind != kirn::ast::StKind::Import ||
                    !statement->foreignImport)
                    filtered.push_back(std::move(statement));
            natBody.swap(filtered);
        }
        if (!natDiags.errorCount()) {
            natChk = std::make_unique<kirn::sema::Checker>(natDiags);
            natChk->checkModule(natBody);
        }
    }

    // emit launcher .cpp embedding every reachable source
    bool directNativeMain = false;
    bool directNativeReturnsInt = false;
    std::string directNativeName;
    std::string nativeText;
    std::ostringstream o;
    o << "// generated by kirn build - standalone Kirn program\n";
    o << "#define KIRN_APP_NAME " << kirn::tomlmini::quote(name) << "\n"
      << "#define KIRN_APP_VERSION "
      << kirn::tomlmini::quote(version.empty() ? "0.0.0" : version) << "\n"
      << "#define KIRN_APP_TARGET " << kirn::tomlmini::quote(opts.target)
      << "\n\n";
    o << "#include \"interp/runtime.h\"\n"
      << "#include \"lex/lexer.h\"\n"
      << "#include \"parser/parser.h\"\n"
      << "#include \"sema/checker.h\"\n\n"
      << "#include <cstdio>\n#include <cstring>\n#include <fstream>\n"
      << "#include <iostream>\n"
      << "#include <sstream>\n\n";
    o << "static const char* kMainSrc = " << cppRawLiteral(mainSrc) << ";\n";
    auto cIdent = [](const std::string& k) {
        std::string r = "M";
        for (char c : k)
            r += isalnum((unsigned char)c) ? c : '_';
        return r;
    };
    for (const auto& [key, src] : embedded)
        o << "static const char* kMod_" << cIdent(key) << " = "
          << cppRawLiteral(src) << ";\n";
    o << "\nstruct Embed { const char* key; const char* src; };\n"
      << "static const Embed kEmbed[] = {\n";
    if (embedded.empty())
        o << "    {\"\", \"\"},\n";   // MSVC rejects size-0 arrays; sentinel kept
    else
        for (const auto& [key, src] : embedded)
            o << "    {\"" << key << "\", kMod_" << cIdent(key) << "},\n";
    o << "};\n\n";
    // Emit lowered C++ scalar function bodies + registration helper.
    if (lowerNative && natChk && !natDiags.errorCount()) {
        std::ostringstream nativeOut;
        auto prog = kirn::backend::emitNative(nativeOut, natBody, *natChk, false);
        bool runtimeFree = true;
        for (const auto& fn : prog.funcs) {
            runtimeFree = runtimeFree && fn.ownerType.empty() && fn.implTrait.empty();
            auto hasRuntimeType = [](const std::string& t) {
                return t.find("kirn::") != std::string::npos;
            };
            runtimeFree = runtimeFree && !hasRuntimeType(fn.retCpp);
            for (const auto& t : fn.pTypes) runtimeFree = runtimeFree && !hasRuntimeType(t);
            for (const auto& group : fn.fnParamTypes)
                for (const auto& t : group) runtimeFree = runtimeFree && !hasRuntimeType(t);
            for (const auto& t : fn.fnReturnTypes) runtimeFree = runtimeFree && !hasRuntimeType(t);
        }
        // The generated body is the final authority: method lowering can
        // introduce a runtime-backed receiver/helper even when its signature
        // metadata is scalar-looking.
        runtimeFree = runtimeFree && nativeOut.str().find("kirn::") == std::string::npos;
        // A scalar, zero-argument `main` is safe to invoke directly from the
        // generated process entry point. Keep the interpreter launcher for
        // non-lowerable mains so strings, collections, imports, and runtime
        // features retain their existing behavior.
        for (const auto& fn : prog.funcs) {
            if (fn.name == "main" && fn.params.empty()) {
                o << "#define KIRN_HAS_NATIVE_MAIN 1\n"
                  << "#define KIRN_NATIVE_MAIN_NAME " << fn.cName << "\n";
                if (fn.retCpp == "int64_t")
                    o << "#define KIRN_NATIVE_MAIN_RET_INT 1\n";
                directNativeMain = opts.release && runtimeFree;
                if (directNativeMain) {
                    directNativeName = fn.cName;
                    directNativeReturnsInt = fn.retCpp == "int64_t";
                }
                break;
            }
        }
        if (!directNativeMain && prog.any) {
            nativeOut.str("");
            nativeOut.clear();
            kirn::backend::emitNative(nativeOut, natBody, *natChk, true);
        }
        if (prog.any) {
            nativeText = nativeOut.str();
            o << "#define KIRN_HAS_NATIVE 1\n"
              << "// ---- native scalar functions (build-time lowered) ----\n"
              << nativeText << "\n";
        }
        // M11 codegen golden hook: dump only the lowered native C++ to the
        // path named by KIRN_DUMP_NATIVE and stop before the toolchain runs.
        if (const char* dumpPath = std::getenv("KIRN_DUMP_NATIVE")) {
            std::ofstream df(dumpPath);
            if (df) {
                df << "#define KIRN_HAS_NATIVE " << (prog.any ? 1 : 0) << "\n";
                df << nativeOut.str();
            }
            return 0;
        }

    }
    o << "int main(int argc, char** argv) {\n"
      << "    if (argc > 1 && (std::strcmp(argv[1], \"--version\") == 0 ||\n"
      << "                     std::strcmp(argv[1], \"-V\") == 0)) {\n"
      << "        std::printf(\"%s v%s (%s)\\n\", KIRN_APP_NAME,\n"
      << "                    KIRN_APP_VERSION, KIRN_APP_TARGET);\n"
      << "        return 0;\n"
      << "    }\n"
      << "#ifdef KIRN_HAS_NATIVE_MAIN\n"
      << "#ifdef KIRN_NATIVE_MAIN_RET_INT\n"
      << "    return (int)kirn_native::KIRN_NATIVE_MAIN_NAME();\n"
      << "#else\n"
      << "    (void)kirn_native::KIRN_NATIVE_MAIN_NAME();\n"
      << "    return 0;\n"
      << "#endif\n"
      << "#endif\n"
      << "#ifndef KIRN_HAS_NATIVE_MAIN\n"
      << "    kirn::DiagEngine diags;\n"
<< "    auto toks = kirn::Lexer(kMainSrc, \"main.kn\", diags).lexAll();\n"
       << "    if (diags.errorCount()) { std::cerr << \"embedded source error\\n\"; "
          "return 65; }\n"
       << "    auto body = kirn::Parser(toks, diags).parseProgram();\n"
       << "    if (diags.errorCount()) { return 65; }\n"
       << "    { kirn::sema::Checker chk(diags); chk.checkModule(body); }\n"
       << "    if (diags.errorCount()) { return 65; }\n"
      << "    kirn::ast::Stmt root;\n"
      << "    root.kind = kirn::ast::StKind::Pass;\n"
      << "    root.body = std::move(body);\n"
      << "    try {\n"
      << "        kirn::interp::Interpreter interp(root);\n"
      << "        for (const auto& e : kEmbed) "
         "if (e.key[0]) interp.addEmbeddedSource(e.key, e.src);\n"
      << "        interp.enableVm();   // bytecode VM is the default runner\n"
      << "#ifdef KIRN_HAS_NATIVE\n"
      << "        kirn_native_register(interp, root.body);\n"
      << "#endif\n"
      // A compiled application owns the process entry point; a Kirn `main`
      // return value is a language result, not an OS status code. Returning
      // it directly truncated values such as 350 to 94 on POSIX, making
      // otherwise successful native builds look like failures.
      << "        (void)interp.run();\n"
      << "        return 0;\n"
      << "    } catch (const kirn::interp::PanicSignal& p) {\n"
      << "        fflush(stdout);\n"
      << "        fputs((\"panic: \" + p.msg + \"\\n\").c_str(), stderr);\n"
      << "        return 70;\n"
      << "    } catch (const kirn::interp::SignalRaise&) {\n"
      << "        fputs(\"panic: uncaught raise\\n\", stderr);\n"
      << "        return 70;\n"
      << "    }\n"
      << "#endif\n"
      << "}\n";

    std::string launcherText;
    if (directNativeMain) {
        std::ostringstream minimal;
        minimal << "// generated by kirn build - direct native scalar\n"
                << "#define KIRN_APP_NAME " << kirn::tomlmini::quote(name) << "\n"
                << "#define KIRN_APP_VERSION "
                << kirn::tomlmini::quote(version.empty() ? "0.0.0" : version)
                << "\n#define KIRN_APP_TARGET "
                << kirn::tomlmini::quote(opts.target) << "\n"
                << nativeText << "\n"
                << "#include <cstring>\n#include <cstdio>\n"
                << "int main(int argc, char** argv) {\n"
                << "    if (argc > 1 && (std::strcmp(argv[1], \"--version\") == 0 ||\n"
                << "                     std::strcmp(argv[1], \"-V\") == 0)) {\n"
                << "        std::printf(\"%s v%s (%s)\\n\", KIRN_APP_NAME,\n"
                << "                    KIRN_APP_VERSION, KIRN_APP_TARGET);\n"
                << "        return 0;\n    }\n"
                << (directNativeReturnsInt
                        ? "    return (int)kirn_native::" + directNativeName + "();\n"
                        : "    (void)kirn_native::" + directNativeName + "();\n"
                          "    return 0;\n")
                << "}\n";
        launcherText = minimal.str();
    } else {
        launcherText = o.str();
    }
    const fs::path launcherPath = outDir / (name + ".cpp");
    writeFile(launcherPath.generic_string(), launcherText);

    // Materialize bundled C/C++ sources referenced by directly lowered extern
    // calls so the native executable links them instead of using dlopen.
    std::vector<fs::path> nativeForeignSources;
    if (nativeText.find("extern \"C\"") != std::string::npos) {
        for (const auto& [key, text] : embedded) {
            if (key.rfind("@ffi/", 0) != 0) continue;
            const std::string rest = key.substr(5);
            const auto slash = rest.find('/');
            if (slash == std::string::npos) continue;
            const std::string language = rest.substr(0, slash);
            if (language != "c" && language != "cpp" && language != "rust" &&
                language != "go") continue;
            fs::path source = outDir / "ffi" / language / rest.substr(slash + 1);
            source += language == "cpp" ? ".cpp" : language == "rust" ? ".rs" :
                      language == "go" ? ".go" : ".c";
            fs::create_directories(source.parent_path(), ec);
            if (writeFile(source, text)) nativeForeignSources.push_back(source);
        }
    }

    // ---- Go-style cross build: one self-contained static binary ----------
    // Compiles the generated launcher TOGETHER WITH the whole Kirn runtime
    // (src/**/*.cpp) using the target's C++ toolchain - the analogue of
    // CGO_ENABLED=0: no prebuilt host libs, nothing external.
    // crossCxx is non-empty exactly when we want the GNU pipeline: any
    // target whose toolchain resolves (env override or PATH probe).
    // Cross targets (non-host) use the GNU pipeline: compile the whole runtime
    // with the target's cross C++ toolchain into a self-contained static
    // binary. Host builds skip this and use the fast MSVC pipeline below
    // (prebuilt runtime .libs + cl.exe) - the "go build"-like path that needs
    // no cross/mingw toolchain.
    // One exe-relative root for the whole build, from the one resolver
    // (phase 0 §5.4). This used to call GetModuleFileNameA twice and derive
    // `binRoot2` inline even though it is the same directory as `binRoot`; the
    // two could only ever agree, so both now go through selfExeDir().
    const std::string binRoot = selfExeDir();
    const bool hostHasMsvc = isHost && resolveHostCl() != "" &&
                             fs::exists(fs::path(binRoot) / "kirn_interp.lib");
    // ASan instruments the WHOLE runtime, so it always uses the whole-runtime
    // pipeline (GNU) rather than the fast launcher-only MSVC path (mixing an
    // instrumented launcher with uninstrumented prebuilt libs is not linkable).
    const bool useGnuCross = !isHost || !hostHasMsvc || opts.asan;
    const std::string srcRoot =
        (fs::path(resourceRoot()) / "src").generic_string();
    // A normal CMake build already produced the exact runtime archives that
    // this generated launcher needs. Reusing them is the Go/Rust/Zig-shaped
    // fast path: compiling an application must not rebuild every interpreter
    // translation unit. Installed trees intentionally fall through to the
    // self-contained source path because only `kirn`/`kirnc` and source data
    // are installed there.
    const std::vector<std::string> prebuiltRuntimeLibs = {
        "libkirn_interp.a", "libkirn_vm.a",     "libkirn_sema.a",
        "libkirn_parser.a", "libkirn_ast.a",    "libkirn_lex.a",
        "libkirn_prepro.a", "libkirn_ffi.a"};
    bool havePrebuiltRuntime = isHost && !opts.asan && !crossCxx.empty();
    for (const auto& lib : prebuiltRuntimeLibs)
        havePrebuiltRuntime =
            havePrebuiltRuntime && fs::is_regular_file(fs::path(binRoot) / lib);
    auto appendForeignGnu = [&](std::ostringstream& cmd) {
        for (const auto& dir : opts.foreignIncludeDirs)
            cmd << " -I\"" << dir << "\"";
        for (const auto& lib : opts.foreignLibs)
            cmd << (lib.rfind("-", 0) == 0 ? " " + lib : " \"" + lib + "\"");
        for (const auto& flag : opts.foreignLinkFlags) cmd << " " << flag;
    };
    std::vector<fs::path> nativeForeignArtifacts;
    if (!nativeForeignSources.empty() && !opts.dryRun) {
        const std::string hostCl = resolveHostCl();
        const bool useMsvcForeign = crossCxx.empty() && !hostCl.empty();
        for (const auto& source : nativeForeignSources) {
            std::string sourceText;
            readFile(source.string(), sourceText);
            const std::string compilerKey = useMsvcForeign ? hostCl : crossCxx;
            const std::string stem = std::to_string(std::hash<std::string>{}(
                source.string() + "\n" + sourceText + "\n" + compilerKey));
            fs::path artifact = outDir / "ffi" / "native" / stem;
            std::string command;
            if (source.extension() == ".c" || source.extension() == ".cpp") {
                if (useMsvcForeign) {
                    artifact += ".obj";
                    command = "cd . && \"" + hostCl + "\" /nologo /c /O2 /EHsc ";
                    if (source.extension() == ".c") command += "/TC ";
                    command += "/Fo\"" + fs::absolute(artifact).generic_string() +
                               "\" \"" + fs::absolute(source).generic_string() + "\"";
                } else {
                    artifact += ".o";
                    command = "cd . && \"" + crossCxx + "\" " +
                              (source.extension() == ".c" ? "-std=c11 " : "-std=c++20 ") +
                              "-O3 -c ";
                    if (source.extension() == ".c") command += "-x c ";
                    command += "\"" + fs::absolute(source).generic_string() +
                               "\" -o \"" + fs::absolute(artifact).generic_string() + "\"";
                }
            } else if (source.extension() == ".rs") {
                artifact += useMsvcForeign ? ".lib" : ".a";
                const char* configured = std::getenv("KIRN_RUSTC");
                const std::string compiler = configured && *configured ? configured : "rustc";
                command = "cd . && \"" + compiler +
                          "\" --crate-type staticlib -O -o \"" +
                          fs::absolute(artifact).generic_string() + "\" \"" +
                          fs::absolute(source).generic_string() + "\"";
            } else {
                artifact += ".a";
                const char* configured = std::getenv("KIRN_GO");
                const std::string compiler = configured && *configured ? configured : "go";
                command = "cd . && GO111MODULE=off \"" + compiler +
                          "\" build -buildmode=c-archive -o \"" +
                          fs::absolute(artifact).generic_string() + "\" \"" +
                          fs::absolute(source).generic_string() + "\"";
            }
            fs::create_directories(artifact.parent_path(), ec);
            if (fs::is_regular_file(artifact)) {
                nativeForeignArtifacts.push_back(std::move(artifact));
                continue;
            }
            if (std::getenv("KIRN_VERBOSE")) std::cerr << "[cmd] " << command << "\n";
            if (std::system(command.c_str()) != 0) {
                std::cerr << "kirn build: native foreign artifact failed for "
                          << source << "\n";
                return 1;
            }
            nativeForeignArtifacts.push_back(std::move(artifact));
        }
    }
    auto appendNativeForeignSources = [&](std::ostringstream& cmd) {
        for (const auto& artifact : nativeForeignArtifacts)
            cmd << " \"" << fs::absolute(artifact).generic_string() << "\"";
    };
    if (havePrebuiltRuntime) {
        const bool wantsObject = opts.compileOnly || opts.obj;
        const std::string outName =
            !opts.outPath.empty()
                ? opts.outPath
                : !opts.defaultOut.empty()
                    ? opts.defaultOut +
                          (opts.emitAsm ? ".s" : wantsObject ? ".o" : hostExeSuffix())
                    : (outDir / (name +
                                 (opts.emitAsm ? ".s"
                                  : wantsObject ? ".o" : (ti ? ti->exeExt : ""))))
                          .generic_string();
        const std::string launcherCpp =
            (outDir / (name + ".cpp")).generic_string();
        fs::path outPath(outName);
        if (outPath.has_parent_path()) fs::create_directories(outPath.parent_path());

        // Host launchers can be reused when their generated source, compiler,
        // policy, and linked runtime archives are unchanged. This follows Go's
        // action-key and Zig's manifest model. The archive size/timestamp pair
        // invalidates the entry after a runtime rebuild without hashing tens of
        // megabytes on every normal build.
        fs::path cachedArtifact;
        const bool cacheableHostArtifact = !opts.compileOnly && !opts.emitAsm &&
                                           !opts.dryRun &&
                                           !std::getenv("KIRN_NO_CACHE") &&
                                           nativeForeignSources.empty();
        if (cacheableHostArtifact)
            cachedArtifact = nativeArtifactCachePath(
                nativeArtifactKey(launcherText, crossCxx, opts,
                                  directNativeMain ? std::vector<fs::path>{}
                                                    : [&] {
                                                        std::vector<fs::path> paths;
                                                        for (const auto& lib : prebuiltRuntimeLibs)
                                                            paths.emplace_back(fs::path(binRoot) / lib);
                                                        return paths;
                                                    }()));
        if (!cachedArtifact.empty() && fs::is_regular_file(cachedArtifact)) {
            std::error_code copyEc;
            fs::copy_file(cachedArtifact, outPath,
                          fs::copy_options::overwrite_existing, copyEc);
            if (!copyEc) {
#if !defined(_WIN32)
                fs::permissions(outPath,
                                fs::perms::owner_read | fs::perms::owner_write |
                                    fs::perms::owner_exec,
                                fs::perm_options::add, copyEc);
#endif
                if (opts.verbose || std::getenv("KIRN_VERBOSE"))
                    std::cerr << "[cache] native artifact hit " << cachedArtifact << "\n";
                std::cout << "built " << outName << " (cache hit)\n";
                return 0;
            }
        }

        std::ostringstream fast;
        fast << "-std=c++20 -D_CRT_SECURE_NO_WARNINGS "
             << (opts.release ? "-O3 -s -w " : "-O1 -g ")
             << "-I\"" << srcRoot << "\" ";
        if (opts.compileOnly || opts.obj || opts.emitAsm) {
            fast << (opts.emitAsm ? "-S " : "-c ") << "-o \""
                 << fs::absolute(outPath).generic_string() << "\" \""
                 << fs::absolute(launcherCpp).generic_string() << "\"";
        } else {
            fast << "-o \"" << fs::absolute(outPath).generic_string()
                 << "\" \"" << fs::absolute(launcherCpp).generic_string()
                 << "\"";
            appendNativeForeignSources(fast);
            if (directNativeMain) {
                if (opts.staticLink) fast << " -static";
                fast << " -static-libgcc -static-libstdc++";
            } else {
                if (opts.staticLink) fast << " -static";
                fast << " -L\"" << fs::absolute(binRoot).generic_string() << "\""
                     << " -lkirn_interp -lkirn_vm -lkirn_sema -lkirn_parser"
                     << " -lkirn_ast -lkirn_lex -lkirn_prepro -lkirn_ffi"
                     << " -pthread -lcrypto -lz -lsqlite3 -ldl";
            }
            appendForeignGnu(fast);
        }
        const std::string command = "cd . && \"" + crossCxx + "\" " + fast.str();
        if (opts.dryRun) {
            std::cout << command << "\n";
            return 0;
        }
        if (opts.verbose || std::getenv("KIRN_VERBOSE"))
            std::cerr << "[cmd] " << command << "\n";
        std::cout << "compiling with cached runtime libraries " << crossCxx
                  << " -> " << outName << "\n";
        const int fastRc = std::system(command.c_str());
        if (fastRc != 0) {
            std::cerr << "kirn build: cached-runtime compilation failed ("
                      << fastRc << ")\n";
            return fastRc == 0 ? 1 : fastRc;
        }
        if (!cachedArtifact.empty()) {
            std::error_code cacheEc;
            fs::create_directories(cachedArtifact.parent_path(), cacheEc);
            if (!cacheEc) {
                fs::copy_file(outPath, cachedArtifact,
                              fs::copy_options::overwrite_existing, cacheEc);
#if !defined(_WIN32)
                if (!cacheEc)
                    fs::permissions(cachedArtifact,
                                    fs::perms::owner_read | fs::perms::owner_write |
                                        fs::perms::owner_exec,
                                    fs::perm_options::add, cacheEc);
#endif
            }
            if (cacheEc && (opts.verbose || std::getenv("KIRN_VERBOSE")))
                std::cerr << "[cache] unable to store native artifact: "
                          << cacheEc.message() << "\n";
        }
        std::cout << ((opts.compileOnly || opts.emitAsm) ? "wrote " : "built ")
                  << outName << "\n";
        return 0;
    }
    if (useGnuCross && !crossCxx.empty()) {
        // A release build whose checked program lowered completely to scalar
        // native code has a self-contained launcher. Do not drag the
        // interpreter (and its OpenSSL/Zlib/SQLite dependencies) into a
        // cross-target binary that cannot use them. This is especially
        // important for llvm-mingw targets, where those target libraries are
        // not supplied by the compiler distribution.
        if (directNativeMain) {
            const std::string outName =
                !opts.outPath.empty()
                    ? opts.outPath
                    : !opts.defaultOut.empty()
                        ? opts.defaultOut + (ti && ti->isWindows ? ".exe" : "")
                        : (outDir / (name + (ti ? ti->exeExt : ""))).generic_string();
            fs::path outPath(outName);
            if (outPath.has_parent_path()) fs::create_directories(outPath.parent_path());
            const std::string launcherCpp = (outDir / (name + ".cpp")).generic_string();
            std::ostringstream command;
            command << "cd . && \"" << crossCxx << "\" -std=c++20 "
                    << (opts.release ? "-O3 -s -w " : "-O1 -g ")
                    << "-static-libgcc -static-libstdc++ -o \""
                    << fs::absolute(outPath).generic_string() << "\" \""
                    << fs::absolute(launcherCpp).generic_string() << "\"";
            if (opts.staticLink) command << " -static";
            appendNativeForeignSources(command);
            appendForeignGnu(command);
            if (opts.dryRun) {
                std::cout << command.str() << "\n";
                return 0;
            }
            if (opts.verbose || std::getenv("KIRN_VERBOSE"))
                std::cerr << "[cmd] " << command.str() << "\n";
            std::cout << "compiling runtime-free native launcher with "
                      << crossCxx << " -> " << outName << "\n";
            const int nativeRc = std::system(command.str().c_str());
            if (nativeRc != 0) {
                std::cerr << "kirn build: cross-compilation failed ("
                          << nativeRc << ")\n";
                return nativeRc == 0 ? 1 : nativeRc;
            }
            std::cout << "built " << outName << "\n";
            return 0;
        }
        auto srcs = collectRuntimeSources(srcRoot);
        if (srcs.empty()) {
            std::cerr << "kirn build: runtime sources not found at "
                      << srcRoot << " (needed for cross builds)\n";
            return 1;
        }
        const std::string outName =
            !opts.outPath.empty()
                ? opts.outPath
                : !opts.defaultOut.empty()
                    ? opts.defaultOut +
                          (ti && ti->isWindows ? ".exe" : "")
                    : (outDir / (name + (ti ? ti->exeExt : ".exe")))
                          .generic_string();
        {
            fs::path op(outName);
            if (op.has_parent_path()) fs::create_directories(op.parent_path());
        }

        // Phase 5 stop-at stages use the same generated, checked launcher as
        // the executable path but stop before linking. This keeps the source
        // graph, diagnostics, and target toolchain identical across `-c`,
        // `-S`, and a normal build.
        if (opts.compileOnly || opts.obj || opts.emitAsm) {
            const std::string suffix = opts.emitAsm ? ".s" : ".o";
            const std::string stageOut =
                !opts.outPath.empty()
                    ? opts.outPath
                    : !opts.defaultOut.empty()
                        ? opts.defaultOut + suffix
                        : (outDir / (name + suffix)).generic_string();
            fs::path stagePath(stageOut);
            if (stagePath.has_parent_path())
                fs::create_directories(stagePath.parent_path());
            const std::string launcherCpp =
                (outDir / (name + ".cpp")).generic_string();
            std::ostringstream stage;
            stage << "-std=c++20 " << (opts.release ? "-O3 -s -w " : "-O1 -g ");
            stage << "-I\"" << srcRoot << "\" ";
            stage << (opts.emitAsm ? "-S " : "-c ");
            stage << "-o \"" << fs::absolute(stagePath).generic_string()
                  << "\" \"" << fs::absolute(launcherCpp).generic_string()
                  << "\"";
            const std::string stageCmd = "\"" + crossCxx + "\" " + stage.str();
            if (opts.dryRun) {
                std::cout << stageCmd << "\n";
                return 0;
            }
            if (opts.verbose || std::getenv("KIRN_VERBOSE"))
                std::cerr << "[cmd] " << stageCmd << "\n";
            int stageRc = std::system(stageCmd.c_str());
            if (stageRc != 0) {
                std::cerr << "kirn build: "
                          << (opts.emitAsm ? "assembly" : "object")
                          << " emission failed (" << stageRc << ")\n";
                return stageRc == 0 ? 1 : stageRc;
            }
            std::cout << "wrote " << (opts.emitAsm ? "assembly " : "object ")
                      << stageOut << "\n";
            return 0;
        }

        // response file keeps the command line short
        const std::string rsp = (outDir / "cross.rsp").generic_string();
        const std::string launcherCpp =
            (outDir / (name + ".cpp")).generic_string();
        {
            std::ostringstream r;
            r << "-std=c++20 -D_CRT_SECURE_NO_WARNINGS ";
            r << (opts.release ? "-O3 -s -w" : "-O1 -g") << " ";
            if (opts.asan) r << "-fsanitize=address -g ";
            if (ti && ti->isWindows)
                r << "-static-libgcc -static-libstdc++ ";
            if (opts.staticLink && !(ti && ti->isWindows)) r << "-static ";
            r << "-I\"" << srcRoot << "\" ";
            r << "-o \"" << fs::absolute(outName).generic_string() << "\" ";
            r << "\"" << fs::absolute(launcherCpp).generic_string() << "\"";
            appendNativeForeignSources(r);
            for (const auto& s : srcs) r << " \"" << s << "\"";
            if (ti && ti->isWindows)
                r << " -lws2_32";
            else
                r << " -pthread -lcrypto -lz -lsqlite3 -ldl";
            appendForeignGnu(r);
            writeFile(rsp, r.str());
        }
        std::cout << "compiling with " << crossCxx << " -> "
                  << outName << " (" << srcs.size() + 1
                  << " translation units)\n";
        std::string cmd =
            "cd . && \"" + crossCxx + "\" @\"" +
            fs::absolute(rsp).generic_string() + "\"";
        if (opts.dryRun) {
            // `-###` is a command oracle, not merely a response-file path.
            // Include the response-file contents so callers can inspect the
            // actual compile/link stages without executing them.
            std::ifstream response(rsp);
            std::string flags((std::istreambuf_iterator<char>(response)),
                              std::istreambuf_iterator<char>());
            std::cout << cmd << "\n" << flags << "\n";
            return 0;
        }
        if (opts.verbose || std::getenv("KIRN_VERBOSE"))
            std::cerr << "[cmd] " << cmd << "\n";
        int rc = std::system(cmd.c_str());
        if (rc != 0) {
            std::cerr << "kirn build: cross-compilation failed (" << rc
                      << ")\n";
            return rc == 0 ? 1 : rc;
        }
        std::cout << "built " << outName << "\n";
        return 0;
    }

    // ---- host build via the prebuilt MSVC runtime libs -------------------
    // compile with the same toolchain cmake uses
    std::string clPath = std::getenv("KIRN_CL") && *std::getenv("KIRN_CL")
                             ? std::getenv("KIRN_CL")
                             : resolveHostCl();

    // NOTE: must not start with '"' — cmd /c strips leading quotes.
    // NOTE: no quoted paths ending in '\' (argv would eat the quote).
    const std::string genCpp = (outDir / (name + ".cpp")).generic_string();
    const std::string outBase =
        !opts.outPath.empty()
            ? opts.outPath
            : !opts.defaultOut.empty() ? opts.defaultOut + ".exe"
                                       : (outDir / name).generic_string();
    if (opts.obj) {
        // -O: object file (+ static .lib via lib.exe); host toolchain only
        if (opts.target != hostTarget()) {
            std::cerr << "kirn build -O: native objects for '" << opts.target
                      << "' need that platform's toolchain\n";
            return 1;
        }
        std::string cmd =
            "cd . && \"" + clPath + "\" /nologo /EHsc /c " +
            detectRuntimeFlags(binRoot) + " /std:c++20" + " /I\"" + binRoot +
            "\\..\\src\"" + " /Fo\"" + outBase + ".obj\" " + genCpp;
        if (std::getenv("KIRN_VERBOSE")) std::cerr << "[cmd] " << cmd << "\n";
        std::cout << "compiling " << outBase << ".obj ...\n";
        int rc = std::system(cmd.c_str());
        if (rc != 0) {
            std::cerr << "kirn build: compilation failed (" << rc << ")\n";
            return rc == 0 ? 1 : rc;
        }
        const char* libTool = std::getenv("KIRN_LIB_TOOL");
        std::string libPath =
            libTool ? libTool
                    : clPath.substr(0, clPath.find_last_of("/\\")) +
                          "/lib.exe";
        std::string arc =
            "cd . && \"" + libPath + "\" /nologo /OUT:" + outBase + ".lib \"" +
            outBase + ".obj\"";
        std::cout << "archiving " << outBase << ".lib ...\n";
        int rc2 = std::system(arc.c_str());
        if (rc2 != 0) {
            std::cerr << "kirn build: lib.exe failed (" << rc2 << ")\n";
            return rc2 == 0 ? 1 : rc2;
        }
        std::cout << "built " << outBase << ".obj + .lib\n";
        return 0;
    }

    std::string flags = detectRuntimeFlags(binRoot);
    if (opts.staticLink) flags += " /MT";
    if (opts.release) {
        // --release: force the optimized MSVC mode on the emitted C++ even if
        // the prebuilt runtime
        // libs are a debug build (optimized launcher, same lib set). A release
        // cache of the runtime yields the full win; see kirn build --release.
        if (flags.find("/O2") == std::string::npos &&
            flags.find("/Ox") == std::string::npos)
            flags += " /O2";
    }
    std::string exeOut = outBase;
    if (exeOut.size() < 4 ||
        _stricmp(exeOut.c_str() + exeOut.size() - 4, ".exe") != 0)
        exeOut += ".exe";
    {
        fs::path op(exeOut);
        if (op.has_parent_path()) fs::create_directories(op.parent_path());
    }
    std::string cmd =
        "cd . && \"" + clPath + "\" /nologo /EHsc " + flags + " /std:c++20" +
        " /I\"" + (fs::path(resourceRoot()) / "src").generic_string() + "\""
        " /Fobuild\\ " + genCpp;
    for (const auto& artifact : nativeForeignArtifacts)
        cmd += " \"" + fs::absolute(artifact).generic_string() + "\"";
    cmd +=
        " /Fe:" + exeOut + " /link /LIBPATH:\"" + binRoot +
        "\" kirn_interp.lib kirn_vm.lib kirn_sema.lib kirn_parser.lib"
        " kirn_ast.lib kirn_lex.lib";
    for (const auto& dir : opts.foreignIncludeDirs) cmd += " /I\"" + dir + "\"";
    for (const auto& lib : opts.foreignLibs) cmd += " " + lib;
    for (const auto& flag : opts.foreignLinkFlags) cmd += " " + flag;
    if (std::getenv("KIRN_VERBOSE")) std::cerr << "[cmd] " << cmd << "\n";
    std::cout << "compiling " << exeOut << " ...\n";
    int rc = std::system(cmd.c_str());
    if (rc != 0) {
        std::cerr << "kirn build: compilation failed (" << rc << ")\n";
        return rc == 0 ? 1 : rc;
    }
    std::cout << "built " << exeOut << "\n";
    return 0;
}

int packLib(const Manifest& m, const BuildOpts& opts) {
    // type-check every source under code/
    int bad = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it("code", ec), end; !ec && it != end;
         it.increment(ec)) {
        if (ec || !it->is_regular_file(ec) ||
            it->path().extension() != ".kn")
            continue;
        std::string src;
        readFile(it->path().string(), src);
        kirn::DiagEngine diags;
        frontEnd(it->path().string(), src, diags);
        if (diags.errorCount()) {
            printDiags(it->path().string(), diags);
            ++bad;
        }
    }
    if (bad) {
        std::cerr << "kirn build pat: " << bad << " file(s) failed checks\n";
        return 1;
    }
    ::regenerateDocs(m);

    // pack manifest + code/ + docs/ into a single distributable
    const fs::path outDir =
        fs::path("build") / (opts.release ? "release" : "debug") / opts.target;
    fs::create_directories(outDir, ec);
    const std::string outPath =
        (outDir / (m.name + "-" + m.version + ".pat")).generic_string();
    std::vector<fs::path> files;
    files.push_back(fs::path("kirn.toml"));
    for (fs::recursive_directory_iterator it("code", ec), end; !ec && it != end;
         it.increment(ec))
        if (!ec && it->is_regular_file(ec)) files.push_back(it->path());
    for (fs::recursive_directory_iterator it("docs", ec), end; !ec && it != end;
         it.increment(ec))
        if (!ec && it->is_regular_file(ec)) files.push_back(it->path());
    if (fs::is_regular_file("README.md")) files.push_back("README.md");
    if (fs::is_regular_file("LICENSE")) files.push_back("LICENSE");
    // Sort the code/ and docs/ sections (leaving the fixed head in place) so the
    // .pat bytes are reproducible. readdir order here would make two builds of
    // the same tree differ, which breaks checksums, `kirn install` diffing and
    // any content-addressed store. A published artifact must be a function of
    // its inputs, not of the filesystem that happened to hold them.
    std::sort(files.begin() + 1, files.end());
    kirn::payload::Sections sections;
    for (const auto& f : files) {
        std::string content;
        if (!readFile(f.string(), content)) continue;
        sections.emplace_back(f.generic_string(), std::move(content));
    }
    writeFile(outPath, kirn::payload::archiveText("PATLIB/1", sections));
    std::cout << "packed " << outPath << " (" << files.size()
              << " files) - ready to publish\n";
    return 0;
}

int buildAppShim(const Manifest& m, BuildOpts& opts) {
    std::string entry = ::resolveEntry(m, ".");
    if (entry.empty()) {
        std::cerr << "kirn build: no entry point found in this directory\n"
                  << "  looked for (in order): kirn.toml [package] main, "
                     "code/main.kn, main.kn, code/pin.kn, pin.kn\n"
                  << "  fix-it: create code/main.kn, or run `kirn new "
                     "<name>`\n";
        return 1;
    }
    std::string mainSrc;
    if (!readFile(entry, mainSrc)) {
        std::cerr << "kirn build: entry '" << entry << "' not found\n";
        return 1;
    }
    std::map<std::string, std::string> embedded;
    gatherEmbedded(entry, mainSrc, embedded);
    return ::buildProgram(m.name,
                        m.version.empty() ? "0.0.1-b3" : m.version, entry,
                        mainSrc, embedded, opts);
}

int cmdBuild(const std::vector<std::string>& args, size_t from) {
    BuildOpts opts;
    std::string positional;
    for (size_t i = from; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "pat") opts.wantPat = true;
        else if (a == "lib") {
            std::cerr << "kirn build: `build lib` was renamed to `build pat`\n";
            return 64;
        }
        else if (a == "--release" || a == "-r") opts.release = true;
        else if (a == "--debug") opts.release = false;
        else if (a == "-S" || a == "-s" || a == "--asm") opts.sasm = true;
        else if (a == "-O" || a == "--obj") opts.obj = true;
        else if (a == "-c") opts.compileOnly = true;
        else if (a == "--emit-asm" || a == "-emit-asm") opts.emitAsm = true;
        else if (a == "-###") opts.dryRun = true;
        else if (a == "-v" || a == "--verbose") opts.verbose = true;
        else if (a == "--runtime") opts.runtimeBackend = true;
        else if (a == "--native" || a == "-N") opts.native_ = true;
        else if (a == "--link-lib" && i + 1 < args.size()) opts.foreignLibs.push_back(args[++i]);
        else if (a.rfind("--link-lib=", 0) == 0) opts.foreignLibs.push_back(a.substr(11));
        else if (a == "--link-flag" && i + 1 < args.size()) opts.foreignLinkFlags.push_back(args[++i]);
        else if (a.rfind("--link-flag=", 0) == 0) opts.foreignLinkFlags.push_back(a.substr(12));
        else if (a == "--include-dir" && i + 1 < args.size()) opts.foreignIncludeDirs.push_back(args[++i]);
        else if (a.rfind("--include-dir=", 0) == 0) opts.foreignIncludeDirs.push_back(a.substr(14));
        else if (a == "--asan") opts.asan = true;
        else if (a == "--static") opts.staticLink = true;
        else if (a == "--install") opts.installArtifact = true;
        else if (a == "--result" && i + 1 < args.size()) opts.resultPath = args[++i];
        else if (a.rfind("--result=", 0) == 0) opts.resultPath = a.substr(9);
        else if (a.rfind("--target=", 0) == 0)
            opts.target = a.substr(9);
        else if (a == "--target" && i + 1 < args.size())
            opts.target = args[++i];
        else if (a == "-o" && i + 1 < args.size())
            opts.outPath = args[++i];
        else if (a.rfind("--output=", 0) == 0)
            opts.outPath = a.substr(9);
        else if (a.size() && a[0] != '-' && positional.empty())
            positional = a;                     // file.kn | . | <dir>
        else {
            std::cerr << "kirn build: unknown option '" << a << "'\n";
            return 64;
        }
    }
    if (opts.target.empty() && std::getenv("KIRN_TARGET"))
        opts.target = std::getenv("KIRN_TARGET");   // GOOS/GOARCH analogue
    if (opts.target.empty()) opts.target = hostTarget();
    if (!validTarget(opts.target)) {
        std::cerr << "kirn build: unknown target '" << opts.target
                  << "' (like 'unknown GOOS' in Go)\n"
                  << "run 'kirn targets' for the supported matrix\n";
        return 64;
    }

    // ---- Go-style single-file mode: kirn build path/to/prog.kn ----------
    // No manifest needed; the binary defaults to ./<stem>.exe in the CWD.
    if (!positional.empty() &&
        positional.rfind(".kn") == positional.size() - 3) {
        fs::path p(positional);
        if (!fs::is_regular_file(p)) {
            std::cerr << "kirn build: file not found: " << positional << "\n";
            return 1;
        }
        p = fs::absolute(p).lexically_normal();
        std::string mainSrc;
        if (!readFile(p.generic_string(), mainSrc)) {
            std::cerr << "kirn build: cannot read '" << positional << "'\n";
            return 1;
        }
        opts.singleFile = true;
        if (opts.outPath.empty())
            opts.defaultOut = p.stem().string();    // ./<stem>[.exe]
        std::map<std::string, std::string> embedded;
        gatherEmbedded(p.generic_string(), mainSrc, embedded,
                       {p.parent_path().generic_string()});
        return ::buildProgram(p.stem().string(), "0.0.0",
                            p.generic_string(), mainSrc, embedded, opts);
    }
    if (!positional.empty() && positional != ".") {
        std::cerr << "kirn build: '" << positional
                  << "' is neither a .kn file nor a project directory\n";
        return 64;
    }

    Manifest m = readManifest(".");
    if (m.name.empty()) {
        std::cerr << "kirn build: no kirn.toml in this directory\n"
                  << "(or compile a single file: kirn build main.kn)\n";
        return 1;
    }
    if (opts.wantPat || m.type == "pat") {
        if (!fs::is_directory("code")) {
            std::cerr << "kirn build pat: no code/ directory\n";
            return 1;
        }
        return ::packLib(m, opts);
    }
    return ::buildAppShim(m, opts);
}

int unpackPat(const std::string& raw, bool global_) {
    std::string text;
    if (!readFile(raw, text)) {
        std::cerr << "kirn install: cannot read bundle '" << raw << "'\n";
        return 1;
    }
    kirn::payload::Sections sections;
    if (!kirn::payload::parseArchive(text, "PATLIB/1", sections)) {
        std::cerr << "kirn install: not a valid .pat bundle\n";
        return 1;
    }

    std::string name;
    for (const auto& s : sections)
        if (s.first == "kirn.toml") {
            Doc d = kirn::tomlmini::parse(s.second);
            name = kirn::tomlmini::get(d, "package", "name");
        }
    if (name.empty()) {
        // greet-0.1.0.pat -> greet
        std::string stem = fs::path(raw).stem().string();
        size_t dash = stem.find('-');
        name = dash == std::string::npos ? stem : stem.substr(0, dash);
    }
    if (name.empty()) {
        std::cerr << "kirn install: cannot determine package name\n";
        return 1;
    }

    fs::path base = pkgBase(global_);
    for (const auto& s : sections)
        writeFile(base / name / fs::path(s.first).generic_string(), s.second);
    std::cout << "installed " << raw << " -> "
              << (base / name / "").string() << " (" << sections.size()
              << " files)\n";
    return 0;
}

// ---------------------------------------------------------------------------

// kirn targets - the `go tool dist list` analogue: every supported
// GOOS/GOARCH-style triple, marked with what this machine can produce.
int cmdTargets() {
    const std::string host = hostTarget();
    std::cout << "TARGET" << std::string(14, ' ') << "BINARY   TOOLCHAIN\n";
    for (const auto& ti : targetMatrix()) {
        std::string t = ti.triple;
        std::cout << t << std::string(20 - t.size(), ' ')
                  << (ti.isWindows ? "<name>.exe" : "<name>")
                  << std::string(7, ' ');
        if (t == host) {
            std::string cxx = ::resolveCrossCxx(&ti);
            if (!cxx.empty())
                std::cout << cxx << "\n";
            else
                std::cout << "(host - prebuilt MSVC libs)\n";
        } else {
            std::string cxx = ::resolveCrossCxx(&ti);
            if (!cxx.empty())
                std::cout << cxx << "\n";
            else {
                std::string envName = "KIRN_CXX_";
                for (const char* p = ti.triple; *p; ++p)
                    envName +=
                        (*p == '-') ? '_' : (char)toupper((unsigned char)*p);
                std::cout << "- no toolchain"
                          << " (set " << envName << "=<g++> for native)\n";
            }
        }
    }
    return 0;
}

void usage() {
    std::cout
        << "kirn - the Kirn language driver\n\n"
        << "usage:\n"
        << "  kirn run .|<file.kn>|<dir>       run a project (requires kirn.toml) or a single .kn file\n"
        << "      FFI: --ffi-sandbox disables in-process native/embed loading\n"
        << "  kirn new <name>                  scaffold an application\n"
        << "  kirn new pat <name>              scaffold a package (pat)\n"
        << "  kirn test [.|file|dir ...]       run *_test.kn files\n"
        << "  kirn fmt [--check|-d|-w] [path] format .kn files deterministically\n"
        << "  kirn check [flags] <file.kn>     lex, parse, and type-check one file\n"
        << "  kirn bench <file.kn> [runs]      measure repeated program/FFI runs\n"
        << "  kirn lint [flags] <file.kn>      type-check and report lint diagnostics\n"
        << "  kirn repl                        evaluate snippats interactively\n"
        << "  kirn env                         print effective toolchain and cache settings\n"
        << "  kirn doctor | ffi --doctor       probe Kirn and foreign-language toolchains\n"
        << "  kirn get|install [-g] <pkg>      install a package\n"
        << "  kirn lsp                        serve diagnostics, completion, hover, and formatting over JSON-RPC stdio\n"
        << "  kirn sync|update|remove <name>   manage project dependencies\n"
        << "  kirn clone <repo>                clone a repository\n"
        << "  kirn build [file.kn|pat]         compile or package a project\n"
        << "      flags: --debug --release --target <triple> --native --asan --static --install --result <dir> -S -O -o <path>\n"
        << "  kirn publish                     package, cache, and checksum a pat\n"
        << "  kirn targets                     list supported target triples\n"
        << "  kirn doc <pat|dir>               serve generated API docs\n"
        << "  kirn list [online]               list installed or registry pats\n";
}

}  // anonymous namespace

namespace kirn {
namespace driver {

// ---------------------------------------------------------------------------
// Public surface: forwarders
// ---------------------------------------------------------------------------
// The definitions above stayed in the file-scope anonymous namespace, exactly
// where they were in tools/kirn.cpp, so their linkage is unchanged. The
// library's real API is the set of forwarders below: they have external
// linkage, match the declarations in driver.h, and let tools/kirn.cpp (and the
// future kirnc) reach the implementation without the anonymous namespace
// leaking.
//
// Forwarders rather than using-declarations on purpose. A using-declaration
// naming an anonymous-namespace member cannot be written (the namespace has no
// name), and declaring the same signature in both the header and the
// anonymous namespace makes every internal call site ambiguous. A forwarder
// keeps one definition and one public entry point, so the 3000 lines above
// stay untouched.
//
// One consequence is visible in the body above: a handful of internal call
// sites are written `::writeManifest(...)` rather than `writeManifest(...)`.
// Those are the helpers that take a driver-owned type (Manifest, BuildOpts,
// TargetInfo). For such an argument, argument-dependent lookup adds
// kirn::driver to the candidate set, where the forwarder below is declared, so
// the unqualified name matches both the internal definition and the public
// entry point. The explicit `::` picks the internal one and keeps the call
// identical to what it was before the split. Helpers taking only std types are
// unaffected and were left exactly as they were.
bool readFile(const std::string& path, std::string& out) {
    return ::readFile(path, out);
}

bool writeFile(const fs::path& path, const std::string& content) {
    return ::writeFile(path, content);
}

std::string trimSlashes(std::string s) {
    return ::trimSlashes(s);
}

std::string lastSegment(const std::string& p) {
    return ::lastSegment(p);
}

const char* shellNullDevice() {
    return ::shellNullDevice();
}

Manifest readManifest(const fs::path& dir) {
    return ::readManifest(dir);
}

void writeManifest(const fs::path& dir, const Manifest& m) {
    return ::writeManifest(dir, m);
}

std::string resolveEntry(const Manifest& m, const fs::path& dir) {
    return ::resolveEntry(m, dir);
}

std::string globalPkgDir() {
    return ::globalPkgDir();
}

std::string globalAppsBinDir() {
    return ::globalAppsBinDir();
}

std::vector<std::string> libDirsFor(const std::string& script) {
    return ::libDirsFor(script);
}

fs::path pkgBase(bool global_) {
    return ::pkgBase(global_);
}

fs::path appsBinDir(bool global_) {
    return ::appsBinDir(global_);
}

std::string selfExeDir() {
    return ::selfExeDir();
}

std::string resourceRoot() {
    return ::resourceRoot();
}

std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
    const std::string& src, kirn::DiagEngine& diags,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::frontEnd(path, src, diags, defines);
}

std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
    const std::string& src, kirn::DiagEngine& diags,
    std::unique_ptr<kirn::sema::Checker>& checker,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::frontEnd(path, src, diags, checker, defines);
}

std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
    const std::string& src, kirn::DiagEngine& diags,
    const kirn::sema::LintConfig& lint,
    const kirn::sema::CheckerSetup& setup,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::frontEnd(path, src, diags, lint, setup, defines);
}

std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
    const std::string& src, kirn::DiagEngine& diags,
    const kirn::sema::LintConfig& lint,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::frontEnd(path, src, diags, lint, defines);
}

std::vector<kirn::ast::StmtP> frontEnd(const std::string& path,
    const std::string& src, kirn::DiagEngine& diags,
    std::unique_ptr<kirn::sema::Checker>& checker,
    const kirn::sema::CheckerSetup& setup,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::frontEnd(path, src, diags, checker, setup, defines);
}

void printDiags(const std::string& path, const kirn::DiagEngine& diags) {
    return ::printDiags(path, diags);
}

int runProgramSrc(const std::string& label, const std::string& src,
    const std::vector<std::string>& dirs,
    const std::map<std::string, std::string>& embedded,
    const std::vector<std::string>& progArgs, bool gc, bool testMode,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::runProgramSrc(label, src, dirs, embedded, progArgs, gc, testMode,
                           defines);
}

int runProgram(const std::string& entryPath,
    const std::vector<std::string>& dirs,
    const std::map<std::string, std::string>& embedded,
    const std::vector<std::string>& progArgs, bool gc, bool testMode,
    const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::runProgram(entryPath, dirs, embedded, progArgs, gc, testMode,
                        defines);
}

int cmdRun(const std::vector<std::string>& args, const char* toolName) {
    std::vector<std::string> cleanArgs;
    std::vector<kirn::prepro::CommandLineDefine> defines;
    std::string defineError;
    if (!splitCommandLineDefines(args, cleanArgs, defines, defineError)) {
        std::cerr << toolName << " run: " << defineError << "\n";
        return 2;
    }
    bool gc = false;
    size_t targetIndex = 0;
    while (targetIndex < cleanArgs.size()) {
        if (cleanArgs[targetIndex] == "--gc") gc = true;
        else if (cleanArgs[targetIndex] == "--ffi") { /* explicit trust opt-in */ }
        else break;
        ++targetIndex;
    }
    if (targetIndex < cleanArgs.size() && cleanArgs[targetIndex] == "--") ++targetIndex;

    const bool hasTarget = targetIndex < cleanArgs.size();
    const std::string target = hasTarget ? cleanArgs[targetIndex] : ".";
    const size_t firstProgramArg = hasTarget ? targetIndex + 1 : targetIndex;
    std::vector<std::string> progArgs(cleanArgs.begin() + firstProgramArg,
                                      cleanArgs.end());

    fs::path file(target);
    if (fs::is_directory(file)) {
        Manifest m = ::readManifest(file);
        std::string entry = ::resolveEntry(m, file);
        if (entry.empty()) {
            std::cerr << toolName << " run: no entry point found in '" << target
                      << "'\n"
                      << "  looked for (in order): kirn.toml [package] main, "
                         "code/main.kn, main.kn, code/pin.kn, pin.kn\n"
                      << "  fix-it: create code/main.kn, or run `kirn new "
                         "<name>` to scaffold a project\n";
            return 66;
        }
        file /= entry;
    }

    if (!fs::is_regular_file(file)) {
        std::cerr << toolName << " run: file not found: " << target << "\n";
        return 66;
    }

    const std::string scriptDir = fs::is_directory(target)
                                      ? target
                                      : file.parent_path().string();
    auto dirs = ::libDirsFor(scriptDir);
    const std::string parent = file.parent_path().string();
    if (!parent.empty() && parent != "." && parent != scriptDir)
        dirs.insert(dirs.begin(), parent);
    return ::runProgram(file.string(), dirs, {}, progArgs, gc, false, defines);
}

int cmdLex(const std::vector<std::string>& args, const char* toolName) {
    return ::cmdLex(args, toolName);
}

int cmdParse(const std::vector<std::string>& args, const char* toolName) {
    return ::cmdParse(args, toolName);
}

int cmdCheck(const std::vector<std::string>& args, const char* toolName) {
    return ::cmdCheck(args, toolName);
}

int cmdPreprocess(const std::vector<std::string>& args, const char* toolName) {
    return ::cmdPreprocess(args, toolName);
}

int cmdHir(const std::vector<std::string>& args, const char* toolName,
           const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::cmdHir(args, toolName, defines);
}

int cmdRt(const std::vector<std::string>& args, const char* toolName,
          const std::vector<kirn::prepro::CommandLineDefine>& defines) {
    return ::cmdRt(args, toolName, defines);
}

MirOutcome produceMir(
    const std::string& file, const char* toolName, bool strict,
    const std::vector<kirn::prepro::CommandLineDefine>& defines,
    bool optimize) {
    return ::produceMir(file, toolName, strict, defines, optimize);
}

MirOutcome::~MirOutcome() = default;

bool resolveSource(const std::string& dotted,
    const std::vector<std::string>& dirs, std::string& path,
    std::string& src) {
    return ::resolveSource(dotted, dirs, path, src);
}

void collectImports(const std::string& path, const std::string& src,
    std::vector<std::string>& names) {
    return ::collectImports(path, src, names);
}

bool gatherEmbedded(const std::string& entry, const std::string& mainSrc,
    std::map<std::string, std::string>& embedded,
    const std::vector<std::string>& extraDirs) {
    return ::gatherEmbedded(entry, mainSrc, embedded, extraDirs);
}

std::string hostTarget() {
    return ::hostTarget();
}

const std::vector<TargetInfo>& targetMatrix() {
    return ::targetMatrix();
}

const TargetInfo* findTarget(const std::string& t) {
    return ::findTarget(t);
}

bool validTarget(const std::string& t) {
    return ::validTarget(t);
}

std::string hostExeSuffix() {
    return ::hostExeSuffix();
}

bool toolchainWorks(const std::string& cxx) {
    return ::toolchainWorks(cxx);
}

std::string resolveCrossCxx(const TargetInfo* ti) {
    return ::resolveCrossCxx(ti);
}

std::string resolveHostCl() {
    return ::resolveHostCl();
}

std::string detectRuntimeFlags(const std::string& binRoot) {
    return ::detectRuntimeFlags(binRoot);
}

std::vector<std::string> collectRuntimeSources(const std::string& srcRoot) {
    return ::collectRuntimeSources(srcRoot);
}

std::string bundleTail(const std::string& name, const std::string& version,
    const std::string& target, const std::string& entry,
    const std::string& entrySrc,
    const std::map<std::string, std::string>& embedded) {
    return ::bundleTail(name, version, target, entry, entrySrc, embedded);
}

bool bundleBinary(const std::string& runner, const fs::path& out,
    const std::string& payload, std::string& err) {
    return ::bundleBinary(runner, out, payload, err);
}

std::string ensureRunner() {
    return ::ensureRunner();
}

std::string emitSasm(const std::string& srcPath,
    const std::vector<kirn::ast::StmtP>& body) {
    return ::emitSasm(srcPath, body);
}

std::string extractApiDocs(const Manifest& m) {
    return ::extractApiDocs(m);
}

bool regenerateDocs(const Manifest& m) {
    return ::regenerateDocs(m);
}

int buildProgram(const std::string& name, const std::string& version,
    const std::string& entry, const std::string& mainSrc,
    const std::map<std::string, std::string>& embedded, BuildOpts& opts) {
    return ::buildProgram(name, version, entry, mainSrc, embedded, opts);
}

int packLib(const Manifest& m, const BuildOpts& opts) {
    return ::packLib(m, opts);
}

int buildAppShim(const Manifest& m, BuildOpts& opts) {
    return ::buildAppShim(m, opts);
}

int cmdBuild(const std::vector<std::string>& args, size_t from) {
    return ::cmdBuild(args, from);
}

int unpackPat(const std::string& raw, bool global_) {
    return ::unpackPat(raw, global_);
}

int cmdTargets() {
    return ::cmdTargets();
}

void warnLegacyEnv() {
    return ::warnLegacyEnv();
}

void usage() {
    return ::usage();
}

}  // namespace driver
}  // namespace kirn
