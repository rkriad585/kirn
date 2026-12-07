// Tree-walking interpreter implementation (plan §10.4).
// Divergences from the eventual compiled semantics, all unobservable in the
// corpus: generator expressions and filter/map chains may materialize eagerly;
// generator functions use pull-driven resumable frames; channels
// declared without capacity queue unboundedly instead of rendezvous-syncing;
// weak fields keep their target alive while any strong handle exists.
#include "interp/runtime.h"
#include "interp/escapes.h"
#include "interp/bigint.h"
#include "interp/wide.h"
#include "ffi/ffi.h"
#include "ffi/discover.h"
#include "ffi/policy.h"
#include "lex/lexer.h"
#include "parser/parser.h"
#include "sema/checker.h"
#include "prepro/prepro.h"
#include "util/tomlmini.h"
#include "support/unicode_tables.h"

#include <numeric>
#include <array>
#include <climits>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <regex>
#include <sstream>
#include <atomic>
#include <set>
#include <thread>
#include <unordered_set>
#include <csignal>
#include <openssl/crypto.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <zlib.h>
#include <sqlite3.h>
#include <mpfr.h>

#ifndef _WIN32
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#ifndef _WIN32
extern char **environ;
#endif

namespace kirn {
namespace interp {

namespace fs = std::filesystem;

// Symbols use one canonical process-local identity per UTF-8 spelling. The
// table is independent of the AST/name resolver so runtime values can cross
// module and FFI boundaries without depending on a compiler symbol table.
namespace {
std::mutex g_symbolMutex;
std::unordered_map<std::string, uint64_t> g_symbolIds;
uint64_t g_nextSymbolId = 1;

static Value internSymbol(std::string text) {
    std::lock_guard<std::mutex> lock(g_symbolMutex);
    auto it = g_symbolIds.find(text);
    if (it == g_symbolIds.end()) {
        const uint64_t id = g_nextSymbolId++;
        it = g_symbolIds.emplace(text, id).first;
    }
    return Value::symbol(std::move(text), it->second);
}
}  // namespace

// Turn a reusable container or an eager generator into the common pull
// source used by lazy method views. Lazy generator frames are single-use by
// design, matching Rust/Go iterator semantics; list-backed sources get their
// own cursor and therefore do not mutate the original list.
static std::shared_ptr<GeneratorState> pullSource(const Value& source) {
    if (source.genState) return source.genState;
    auto state = std::make_shared<GeneratorState>();
    auto values = source.vec;
    auto cursor = std::make_shared<size_t>(0);
    state->pull = [values, cursor](Value& out) {
        if (!values || *cursor >= values->size()) return false;
        out = (*values)[(*cursor)++];
        return true;
    };
    return state;
}

#ifndef _WIN32
// A deliberately small native tier.  It only accepts closed integer stack
// programs, so generated code cannot observe or mutate Kirn runtime state.
static std::shared_ptr<Interpreter::VmNativeJitEntry>
compileVmNativeJit(const kirn::vm::VmFunction& vf) {
    using Entry = Interpreter::VmNativeJitEntry;
    if (vf.interpreted || vf.nParams != 1 || vf.code.empty()) return nullptr;
    for (const auto& name : vf.paramNames)
        if (name.empty()) return nullptr;

    std::string src;
    src += "#include <cstdint>\n#include <limits>\n\n";
    src += "extern \"C\" int64_t kirn_jit(int64_t, bool*);\n";
    src += "extern \"C\" int64_t kirn_jit(int64_t a0, bool* ok) {\n";
    src += "  *ok = true; int64_t s[" + std::to_string(vf.code.size() + 8) + "]; int sp=0;\n";
    for (size_t i = 0; i < vf.slotNames.size(); ++i) {
        src += "  int64_t l" + std::to_string(i) + "=0;\n";
        if (!vf.paramNames.empty() && vf.slotNames[i] == vf.paramNames[0])
            src += "  l" + std::to_string(i) + "=a0;\n";
    }
    for (size_t ip = 0; ip < vf.code.size(); ++ip)
        src += "L" + std::to_string(ip) + ":;\n";
    // The labels above are replaced by the actual instruction bodies below;
    // emit in a second pass so every branch target is a valid C++ label.
    src.resize(src.find("L0:;\n"));
    for (size_t ip = 0; ip < vf.code.size(); ++ip) {
        const auto& in = vf.code[ip];
        src += "L" + std::to_string(ip) + ":;\n";
        auto jump = [&](int32_t off) -> std::string {
            int64_t target = static_cast<int64_t>(ip) + off;
            if (target < 0 || target >= static_cast<int64_t>(vf.code.size())) return {};
            return "L" + std::to_string(target);
        };
        switch (in.op) {
        case vm::OP_INT:
            if (in.a < 0 || static_cast<size_t>(in.a) >= vf.constants.size() ||
                vf.constants[static_cast<size_t>(in.a)].k != VK::Int) return nullptr;
            src += "s[sp++]=" + std::to_string(vf.constants[static_cast<size_t>(in.a)].i) + ";\n";
            break;
        case vm::OP_LOAD_LOCAL:
            if (in.a < 0 || static_cast<size_t>(in.a) >= vf.slotNames.size()) return nullptr;
            src += "s[sp++]=l" + std::to_string(in.a) + ";\n";
            break;
        case vm::OP_STORE_LOCAL:
            if (in.a < 0 || static_cast<size_t>(in.a) >= vf.slotNames.size()) return nullptr;
            src += "l" + std::to_string(in.a) + "=s[--sp];\n";
            break;
        case vm::OP_TRUE: src += "s[sp++]=1;\n"; break;
        case vm::OP_FALSE: src += "s[sp++]=0;\n"; break;
        case vm::OP_BINARY_ADD: src += "{int64_t z; if(__builtin_add_overflow(s[sp-2],s[sp-1],&z)){*ok=false;return 0;} s[--sp-1]=z;}\n"; break;
        case vm::OP_BINARY_SUB: src += "{int64_t z; if(__builtin_sub_overflow(s[sp-2],s[sp-1],&z)){*ok=false;return 0;} s[--sp-1]=z;}\n"; break;
        case vm::OP_BINARY_MUL: src += "{int64_t z; if(__builtin_mul_overflow(s[sp-2],s[sp-1],&z)){*ok=false;return 0;} s[--sp-1]=z;}\n"; break;
        case vm::OP_LT: case vm::OP_LE: case vm::OP_GT: case vm::OP_GE:
        case vm::OP_EQ: case vm::OP_NE: {
            const char* op = in.op == vm::OP_LT ? "<" : in.op == vm::OP_LE ? "<=" :
                in.op == vm::OP_GT ? ">" : in.op == vm::OP_GE ? ">=" :
                in.op == vm::OP_EQ ? "==" : "!=";
            src += "s[sp-2]=s[sp-2]" + std::string(op) + "s[sp-1]; --sp;\n";
            break;
        }
        case vm::OP_NEG: src += "if(s[sp-1]==std::numeric_limits<int64_t>::min()){*ok=false;return 0;} s[sp-1]=-s[sp-1];\n"; break;
        case vm::OP_JUMP: {
            auto label = jump(in.a); if (label.empty()) return nullptr;
            src += "goto " + label + ";\n"; break;
        }
        case vm::OP_JUMP_IF_FALSE: case vm::OP_JUMP_IF_TRUE: {
            auto label = jump(in.a); if (label.empty()) return nullptr;
            src += "if(" + std::string(in.op == vm::OP_JUMP_IF_TRUE ? "s[--sp]" : "!s[--sp]") + ") goto " + label + ";\n";
            break;
        }
        case vm::OP_CALL_NAME:
            if (in.b != 1 || in.a < 0 || static_cast<size_t>(in.a) >= vf.strConsts.size() ||
                vf.strConsts[static_cast<size_t>(in.a)] != vf.name) return nullptr;
            src += "{bool child=true; int64_t z=kirn_jit(s[--sp],&child); if(!child){*ok=false;return 0;} s[sp++]=z;}\n";
            break;
        case vm::OP_POP: src += "--sp;\n"; break;
        case vm::OP_SCOPE_ENTER: case vm::OP_SCOPE_LEAVE: case vm::OP_EXPR:
            break;
        case vm::OP_RETURN: src += "return sp ? s[--sp] : 0;\n"; break;
        case vm::OP_RETURN_NONE: src += "return 0;\n"; break;
        default:
            return nullptr;
        }
    }
    src += "*ok=false; return 0;\n}\n";

    char dirTemplate[] = "/tmp/kirn-jit-XXXXXX";
    char* dir = mkdtemp(dirTemplate);
    if (!dir) return nullptr;
    fs::path root(dir), cpp = root / "unit.cpp", so = root / "unit.so";
    { std::ofstream out(cpp); if (!out) return nullptr; out << src; }
    std::string cmd = "clang++ -std=c++20 -O3 -shared -fPIC " + cpp.string() +
                      " -o " + so.string();
    cmd += " >/dev/null 2>&1";
    if (std::system(cmd.c_str()) != 0) { fs::remove_all(root); return nullptr; }
    void* handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) { fs::remove_all(root); return nullptr; }
    auto fn = reinterpret_cast<Entry::Fn>(dlsym(handle, "kirn_jit"));
    if (!fn) { dlclose(handle); fs::remove_all(root); return nullptr; }
    fs::remove(cpp); fs::remove(so); fs::remove(root);
    auto entry = std::make_shared<Entry>(); entry->handle = handle; entry->fn = fn;
    return entry;
}
#endif

namespace vm = kirn::vm;
using namespace kirn::vm;

using kirn::i128;
using kirn::u128;

using ast::CallArg;
using ast::Expr;
using ast::Param;
using ast::Pat;
using ast::Stmt;

void panicHere(const std::string& msg) {
    PanicSignal sig;
    sig.msg = msg;
    sig.frames = g_panicFrames;
    throw sig;
}

// C4996-safe environment lookup (getenv is deprecated on MSVC).
const char* envGet(const char* name) {
#if defined(_MSC_VER)
    size_t needed = 0;
    char* buf = nullptr;
    if (_dupenv_s(&buf, &needed, name) == 0 && buf) return buf;
    return nullptr;
#else
    return std::getenv(name);
#endif
}

thread_local std::vector<std::string> g_panicFrames;
thread_local size_t g_callDepth = 0;
thread_local ThreadImpl* g_currentTask = nullptr;
thread_local GeneratorState* g_generatorProducer = nullptr;

thread_local TaskScheduler* TaskScheduler::current_ = nullptr;
thread_local size_t TaskScheduler::currentIndex_ = 0;

TaskScheduler::~TaskScheduler() { shutdown(); }

void TaskScheduler::start(size_t workers) {
    if (!workers_.empty()) return;
    workers = std::max<size_t>(2, workers);
    queues_.reserve(workers);
    for (size_t i = 0; i < workers; ++i)
        queues_.push_back(std::make_unique<Queue>());
    stopping_ = false;
    for (size_t i = 0; i < workers; ++i)
        workers_.emplace_back([this, i] { worker(i); });
}

bool TaskScheduler::take(size_t index, Job& job) {
    if (index < queues_.size()) {
        std::lock_guard<std::mutex> lk(queues_[index]->m);
        if (!queues_[index]->jobs.empty()) {
            job = std::move(queues_[index]->jobs.back());
            queues_[index]->jobs.pop_back();
            return true;
        }
    }
    for (size_t n = 0; n < queues_.size(); ++n) {
        size_t victim = (index + n + 1) % queues_.size();
        std::lock_guard<std::mutex> lk(queues_[victim]->m);
        if (!queues_[victim]->jobs.empty()) {
            job = std::move(queues_[victim]->jobs.front());
            queues_[victim]->jobs.pop_front();
            return true;
        }
    }
    return false;
}

void TaskScheduler::enqueue(Job job) {
    if (!job || queues_.empty()) return;
    // Local pushes and pops are LIFO, keeping short async chains cache-local;
    // idle workers steal the oldest item from the front. External producers
    // retain round-robin placement so one caller cannot monopolize a worker.
    size_t index = current_ == this
        ? currentIndex_
        : nextQueue_.fetch_add(1, std::memory_order_relaxed) % queues_.size();
    {
        std::lock_guard<std::mutex> lk(queues_[index]->m);
        queues_[index]->jobs.push_back(std::move(job));
    }
    wakeCv_.notify_one();
}

bool TaskScheduler::runOne() {
    if (queues_.empty()) return false;
    size_t index = current_ == this ? currentIndex_ : 0;
    Job job;
    if (!take(index, job)) return false;
    job();
    return true;
}

size_t TaskScheduler::workerIndex() {
    return current_ ? currentIndex_ : 0;
}

bool TaskScheduler::helpCurrent() {
    return current_ && current_->runOne();
}

void TaskScheduler::worker(size_t index) {
    current_ = this;
    currentIndex_ = index;
    for (;;) {
        Job job;
        if (take(index, job)) {
            job();
            continue;
        }
        std::unique_lock<std::mutex> lk(wakeM_);
        wakeCv_.wait(lk, [this] {
            if (stopping_) return true;
            for (const auto& q : queues_) {
                std::lock_guard<std::mutex> qlk(q->m);
                if (!q->jobs.empty()) return true;
            }
            return false;
        });
        if (stopping_) {
            Job finalJob;
            if (!take(index, finalJob)) break;
            finalJob();
        }
    }
    current_ = nullptr;
}

void TaskScheduler::shutdown() {
    if (workers_.empty()) return;
    stopping_ = true;
    wakeCv_.notify_all();
    for (auto& worker : workers_)
        if (worker.joinable()) worker.join();
    workers_.clear();
    queues_.clear();
}
static thread_local Interpreter* g_nativeInterpreter = nullptr;

CallFrameGuard::CallFrameGuard(std::string name, uint32_t line, uint32_t col) {
    std::string frame = "in " + name;
    if (line) {
        frame += " (line " + std::to_string(line);
        if (col) frame += ":" + std::to_string(col);
        frame += ")";
    }
    g_panicFrames.push_back(std::move(frame));
}
CallFrameGuard::~CallFrameGuard() {
    g_panicFrames.pop_back();
}

// forward decls (defined near the bottom of this file)
static void mapNamedIntoPos(const std::vector<std::string>& slots,
                            std::vector<Value>& pos,
                            std::vector<std::pair<std::string, Value>>& named);
static Value lockHeap(const Value& v);
static size_t normIndex(int64_t len, int64_t idx);
static Value sliceOf(const Value& obj, int64_t lo, int64_t hi, bool incl,
                     int64_t step);
static Value sliceOfDescriptor(const Value& obj, const Value& descriptor);
static bool valEq(const Value& a, const Value& b);
static bool valLess(const Value& a, const Value& b);

static void checkTaskCancellation() {
    if (g_currentTask && g_currentTask->aborted.load())
        throw SignalCancel{};
}

// M3: sets are true sets — every construction path dedupes (previously only
// `add`/`insert` did, so literals/comprehensions kept duplicates). O(n^2) but
// set construction is not a hot loop.
static Value makeSet(std::vector<Value> items) {
    std::vector<Value> out;
    out.reserve(items.size());
    for (auto& v : items) {
        bool dup = false;
        for (auto& e : out)
            if (valEq(e, v)) { dup = true; break; }
        if (!dup) out.push_back(std::move(v));
    }
    return Value::set(std::move(out));
}

// M3: dict insertion is last-wins (Python/PEP 448), preserving the first
// insertion position. Replaces the old tree-walker panic on duplicate literal
// keys, which also diverged from the VM (which kept both).
static void dictPutInPlace(Value& d, Value key, Value val) {
    for (auto& kv : *d.map)
        if (valEq(kv.first, key)) { kv.second = std::move(val); return; }
    d.map->emplace_back(std::move(key), std::move(val));
}

// ---------------------------------------------------------------------------
// environments & small helpers
// ---------------------------------------------------------------------------

// Hidden frame slot that carries a pipe body's topic value. Not a valid user
// identifier, so it cannot collide with a real binding.
static const char kPipeTopic[] = "%";

struct EnvS {
    std::unordered_map<std::string, Value> vars;
    Env parent;

    const Value* find(const std::string& n) const {
        for (const EnvS* e = this; e; e = e->parent.get()) {
            auto it = e->vars.find(n);
            if (it != e->vars.end()) return &it->second;
        }
        return nullptr;
    }
    Value* findRef(const std::string& n) {
        for (EnvS* e = this; e; e = e->parent.get()) {
            auto it = e->vars.find(n);
            if (it != e->vars.end()) return &it->second;
        }
        return nullptr;
    }
    // Erase a binding from the frame where it actually lives (walk the chain).
    // Returns true if found+erased.
    bool unbind(const std::string& n) {
        for (EnvS* e = this; e; e = e->parent.get()) {
            auto it = e->vars.find(n);
            if (it != e->vars.end()) { e->vars.erase(it); return true; }
        }
        return false;
    }
    EnvS* root() {
        EnvS* e = this;
        while (e->parent) e = e->parent.get();
        return e;
    }
};

static Env makeChild(Env parent) {
    auto e = std::make_shared<EnvS>();
    e->parent = std::move(parent);
    return e;
}

// A spawned task must not retain the caller's live lexical frame. The caller
// continues declaring bindings after the spawn expression, while the task may
// resolve captures concurrently. Copy the environment chain at the spawn
// boundary; Values themselves keep their intentional sharing semantics for
// channels, locks, and other runtime handles.
static Env snapshotEnv(const Env& source) {
    if (!source) return nullptr;
    Env parent = snapshotEnv(source->parent);
    Env copy = makeChild(std::move(parent));
    copy->vars = source->vars;
    return copy;
}

// A task handle can be awaited by multiple consumers.  std::thread::join is
// not itself concurrent-safe, so serialize the one-time join state with the
// same mutex that publishes `done` and the task result. Callers must only use
// this after observing completion; otherwise joining while holding the mutex
// could prevent threadEntry from publishing completion.
static void joinThreadOnce(const std::shared_ptr<ThreadImpl>& task) {
    if (!task) return;
    bool detach = false;
    {
        std::lock_guard<std::mutex> lk(task->m);
        if (task->joined) return;
        if (!task->th.joinable()) {
            task->joined = true;
            return;
        }
        // Claim the one-time join while protected, but never hold this mutex
        // across join: explicit sync.WaitGroup threads do not publish the
        // ThreadImpl::done flag, and task threads need the mutex to publish it.
        task->joined = true;
        detach = std::this_thread::get_id() == task->th.get_id();
    }
    if (detach) task->th.detach();
    else task->th.join();
}

// ---- AST deep-clone (used by single-inheritance merging, mergeInheritance) --
// Structs have unique_ptr members (no default copy); these cloners cover
// precisely the node shapes a class/struct declaration can carry.

static ast::TypeP cloneType(const ast::Type* t) {
    if (!t) return nullptr;
    auto c = std::make_unique<ast::Type>();
    c->kind = t->kind;
    c->span = t->span;
    c->name = t->name;
    c->refMut = t->refMut;
    if (t->inner) c->inner = cloneType(t->inner.get());
    for (const auto& g : t->generics) c->generics.push_back(cloneType(g.get()));
    for (const auto& p : t->params) c->params.push_back(cloneType(p.get()));
    if (t->ret) c->ret = cloneType(t->ret.get());
    return c;
}

static ast::TypeP cloneType(const ast::Type* t);
static ast::ExprP cloneExpr(const ast::Expr* e);
static ast::StmtP cloneStmt(const ast::Stmt* s);

static ast::PatP clonePat(const ast::Pat* p) {
    if (!p) return nullptr;
    auto c = std::make_unique<ast::Pat>();
    c->kind = p->kind;
    c->span = p->span;
    c->ctorName = p->ctorName;
    c->bindName = p->bindName;
    c->restName = p->restName;
    c->hasRest = p->hasRest;
    c->restIndex = p->restIndex;
    c->inclusive = p->inclusive;
    c->literal = cloneExpr(p->literal.get());
    c->lo = clonePat(p->lo.get());
    c->hi = clonePat(p->hi.get());
    c->bindType = cloneType(p->bindType.get());
    c->aliasSub = clonePat(p->aliasSub.get());
    c->inner = clonePat(p->inner.get());
    for (const auto& el : p->elems) c->elems.push_back(clonePat(el.get()));
    for (const auto& f : p->fields) {
        ast::PatField nf;
        nf.name = f.name;
        nf.pat = clonePat(f.pat.get());
        c->fields.push_back(std::move(nf));
    }
    for (const auto& a : p->alts) c->alts.push_back(clonePat(a.get()));
    return c;
}

static ast::ExprP cloneExpr(const ast::Expr* e) {
    if (!e) return nullptr;
    auto c = std::make_unique<ast::Expr>();
    c->kind = e->kind;
    c->span = e->span;
    c->text = e->text;
    c->flavor = e->flavor;
    c->op = e->op;
    c->nilSafe = e->nilSafe;
    c->lhs = cloneExpr(e->lhs.get());
    c->rhs = cloneExpr(e->rhs.get());
    c->cond = cloneExpr(e->cond.get());
    if (e->pat) c->pat = clonePat(e->pat.get());
    c->newType = cloneType(e->newType.get());
    for (const auto& a : e->args) {
        ast::CallArg ca;
        ca.name = a.name;
        ca.value = cloneExpr(a.value.get());
        c->args.push_back(std::move(ca));
    }
    c->lambdaParams = e->lambdaParams;
    for (const auto& el : e->elems) c->elems.push_back(cloneExpr(el.get()));
    for (const auto& pr : e->pairs)
        c->pairs.emplace_back(cloneExpr(pr.first.get()),
                              cloneExpr(pr.second.get()));
    for (const auto& arm : e->matchArms) {
        ast::MatchArm na;
        na.pat = clonePat(arm.pat.get());
        na.guard = cloneExpr(arm.guard.get());
        for (const auto& b : arm.body) na.body.push_back(cloneStmt(b.get()));
        c->matchArms.push_back(std::move(na));
    }
    return c;
}

static ast::FieldDecl cloneField(const ast::FieldDecl& f) {
    ast::FieldDecl nf;
    nf.weak = f.weak;
    nf.mutable_ = f.mutable_;
    nf.pub = f.pub;
    nf.name = f.name;
    nf.span = f.span;
    nf.type = cloneType(f.type.get());
    nf.defaultValue = cloneExpr(f.defaultValue.get());
    return nf;
}

static ast::StmtP cloneStmt(const ast::Stmt* s) {
    if (!s) return nullptr;
    auto c = std::make_unique<ast::Stmt>();
    c->kind = s->kind;
    c->span = s->span;
    c->name = s->name;
    c->pub = s->pub;
    c->externDef = s->externDef;
    c->externLibrary = s->externLibrary;
    c->externSymbol = s->externSymbol;
    c->baseName = s->baseName;
    c->catchParam = s->catchParam;
    c->ret = cloneType(s->ret.get());
    c->augOp = s->augOp;
    c->label = s->label;
    c->varKw = s->varKw;
    c->moduleName = s->moduleName;
    c->foreignImport = s->foreignImport;
    c->foreignEmbed = s->foreignEmbed;
    c->foreignSource = s->foreignSource;
    c->foreignLang = s->foreignLang;
    c->importAlias = s->importAlias;
    c->starImport = s->starImport;
    c->fromImport = s->fromImport;
    c->implTrait = cloneType(s->implTrait.get());
    c->implType = cloneType(s->implType.get());
    c->declType = cloneType(s->declType.get());
    c->value = cloneExpr(s->value.get());
    c->target = cloneExpr(s->target.get());
    for (const auto& p : s->params) {
        ast::Param np;
        np.name = p.name;
        np.mutable_ = p.mutable_;
        np.variadic = p.variadic;
        np.selfParam = p.selfParam;
        np.span = p.span;
        np.type = cloneType(p.type.get());
        np.defaultValue = cloneExpr(p.defaultValue.get());
        c->params.push_back(std::move(np));
    }
    for (const auto& f : s->fields) c->fields.push_back(cloneField(f));
    for (const auto& e : s->exprs) c->exprs.push_back(cloneExpr(e.get()));
    for (const auto& b : s->body) c->body.push_back(cloneStmt(b.get()));
    for (const auto& b : s->elseBody) c->elseBody.push_back(cloneStmt(b.get()));
    for (const auto& b : s->elifBodies) c->elifBodies.push_back(cloneStmt(b.get()));
    c->pat = clonePat(s->pat.get());
    c->cond = cloneExpr(s->cond.get());
    for (const auto& se : s->seedExprs) c->seedExprs.push_back(cloneExpr(se.get()));
    for (const auto& arm : s->arms) {
        ast::MatchArm na;
        na.pat = clonePat(arm.pat.get());
        na.guard = cloneExpr(arm.guard.get());
        for (const auto& b : arm.body) na.body.push_back(cloneStmt(b.get()));
        c->arms.push_back(std::move(na));
    }
    c->selBiased = s->selBiased;
    for (const auto& arm : s->selArms) {
        ast::Stmt::SelArm na;
        na.bind = arm.bind;
        na.chanOp = cloneExpr(arm.chanOp.get());
        na.guard = cloneExpr(arm.guard.get());
        for (const auto& b : arm.body) na.body.push_back(cloneStmt(b.get()));
        c->selArms.push_back(std::move(na));
    }
    return c;
}

static int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
        .count();
}

// M9: readiness bus for `select`. A select that waits on channels/tasks would
// otherwise have to wake every millisecond and re-scan its arms. Channel sends,
// closes, task completion and task abort bump a generation counter; a waiting
// select snapshots it before scanning and sleeps until the generation changes
// or the nearest timer deadline expires. The snapshot-before-scan ordering
// closes the lost-wakeup race: an event that lands between snapshot and scan is
// either observed by the scan or bumps the generation, so the following wait
// returns immediately. Gate arms still use the short poll because a cached gate
// expression has no notification source.
namespace {
struct ValueContainerRegistry {
    std::mutex m;
    std::vector<std::weak_ptr<std::vector<Value>>> vecs;
    std::vector<std::weak_ptr<std::vector<std::pair<Value, Value>>>> maps;
};

ValueContainerRegistry& valueContainerRegistry() {
    static ValueContainerRegistry r;
    return r;
}

} // namespace

void trackValueVec(const std::shared_ptr<std::vector<Value>>& value) {
    auto& r = valueContainerRegistry();
    std::lock_guard<std::mutex> lock(r.m);
    r.vecs.emplace_back(value);
}

void trackValueMap(
    const std::shared_ptr<std::vector<std::pair<Value, Value>>>& value) {
    auto& r = valueContainerRegistry();
    std::lock_guard<std::mutex> lock(r.m);
    r.maps.emplace_back(value);
}

void releaseValueContainerCycles() {
    auto& r = valueContainerRegistry();
    std::vector<std::shared_ptr<std::vector<Value>>> vecs;
    std::vector<std::shared_ptr<std::vector<std::pair<Value, Value>>>> maps;
    {
        std::lock_guard<std::mutex> lock(r.m);
        for (const auto& weak : r.vecs)
            if (auto value = weak.lock()) vecs.push_back(std::move(value));
        for (const auto& weak : r.maps)
            if (auto value = weak.lock()) maps.push_back(std::move(value));
        r.vecs.clear();
        r.maps.clear();
    }
    // At interpreter teardown all interpreter roots have already been
    // released. Any remaining tracked container is therefore an unreachable
    // cycle (or a container retained only by another such cycle). Clearing its
    // elements breaks the shared_ptr cycle before the registry handles leave.
    for (auto& value : vecs) value->clear();
    for (auto& value : maps) value->clear();
}

namespace {

struct HeapRegistry {
    std::mutex m;
    std::vector<std::weak_ptr<HeapObj>> objects;
};

HeapRegistry& heapRegistry() {
    static HeapRegistry r;
    return r;
}

void registerHeapObject(const std::shared_ptr<HeapObj>& object) {
    auto& r = heapRegistry();
    std::lock_guard<std::mutex> lock(r.m);
    r.objects.emplace_back(object);
}

// Enumerate strong Heap handles nested in a runtime value. Weak handles are
// intentionally not followed: their purpose is to break ownership cycles.
template <class F>
void visitHeapRefs(const Value& value, F&& fn,
                  std::unordered_set<const void*>& seen) {
    if (value.k == VK::Heap && value.heap) {
        fn(value.heap.get());
        return;
    }
    if (value.k == VK::List || value.k == VK::Tuple || value.k == VK::Set ||
        value.k == VK::Deque || value.k == VK::Gen) {
        if (!value.vec || !seen.insert(value.vec.get()).second) return;
        for (const auto& item : *value.vec) visitHeapRefs(item, fn, seen);
        return;
    }
    if (value.k == VK::Dict || value.k == VK::Counter) {
        if (!value.map || !seen.insert(value.map.get()).second) return;
        for (const auto& pair : *value.map) {
            visitHeapRefs(pair.first, fn, seen);
            visitHeapRefs(pair.second, fn, seen);
        }
        return;
    }
    if (value.k == VK::Struct || value.k == VK::Result || value.k == VK::EnumV) {
        for (const auto& field : value.fields) visitHeapRefs(field.second, fn, seen);
        for (const auto& item : value.payload) visitHeapRefs(item, fn, seen);
    }
}

size_t collectHeapCycles() {
    auto& r = heapRegistry();
    std::vector<std::shared_ptr<HeapObj>> objects;
    {
        std::lock_guard<std::mutex> lock(r.m);
        auto out = r.objects.begin();
        for (auto it = r.objects.begin(); it != r.objects.end(); ++it) {
            if (auto object = it->lock()) {
                objects.push_back(std::move(object));
                *out++ = *it;
            }
        }
        r.objects.erase(out, r.objects.end());
    }
    if (objects.empty()) return 0;

    std::unordered_map<const HeapObj*, size_t> index;
    for (size_t i = 0; i < objects.size(); ++i) index[objects[i].get()] = i;
    std::vector<std::vector<size_t>> edges(objects.size());
    std::vector<size_t> incoming(objects.size(), 0);
    for (size_t i = 0; i < objects.size(); ++i) {
        std::unordered_set<const void*> seen;
        auto add = [&](const HeapObj* target) {
            auto it = index.find(target);
            if (it != index.end()) {
                edges[i].push_back(it->second);
                ++incoming[it->second];
            }
        };
        for (const auto& field : objects[i]->fields)
            visitHeapRefs(field.second, add, seen);
    }

    std::vector<bool> reachable(objects.size(), false);
    std::vector<size_t> work;
    for (size_t i = 0; i < objects.size(); ++i) {
        // `objects` contributes exactly one strong reference to each object.
        // Anything beyond that and the graph's incoming edges is an external
        // root (a live binding, argument, task, or container).
        const size_t owned = objects[i].use_count() > 0
                                 ? objects[i].use_count() - 1
                                 : 0;
        if (owned > incoming[i]) {
            reachable[i] = true;
            work.push_back(i);
        }
    }
    while (!work.empty()) {
        size_t i = work.back();
        work.pop_back();
        for (size_t next : edges[i])
            if (!reachable[next]) {
                reachable[next] = true;
                work.push_back(next);
            }
    }

    size_t collected = 0;
    for (size_t i = 0; i < objects.size(); ++i) {
        if (reachable[i]) continue;
        objects[i]->fields.clear();
        ++collected;
    }
    return collected;
}

struct SelectBus {
    std::mutex m;
    std::condition_variable cv;
    uint64_t gen = 0;
};
SelectBus& selectBus() {
    static SelectBus bus;
    return bus;
}
void notifySelectWaiters() {
    SelectBus& bus = selectBus();
    {
        std::lock_guard<std::mutex> lk(bus.m);
        ++bus.gen;
    }
    bus.cv.notify_all();
}
// A select gate is evaluated once before the wait loop, so only gates backed by
// shared mutable state can change while the select sleeps. Scalar gates
// (Bool/Int/Float/BigInt/Decimal/Bytes) are immutable snapshots and need no
// poll; the mutable reference containers keep the short poll.
bool selectGateCanChange(const Value& v) {
    switch (v.k) {
        case VK::ByteArray:
        case VK::View:
        case VK::Deque:
        case VK::Counter:
            return true;
        default:
            return false;
    }
}
}  // namespace

static void ipow64(int64_t base, int64_t exp, int64_t& out) {
    i128 result = 1;
    i128 factor = base;
    while (exp > 0) {
        if (exp & 1) result *= factor;
        exp >>= 1;
        if (exp) factor *= factor;
    }
    if (result < i128(LLONG_MIN) || result > i128(LLONG_MAX))
        panicHere("integer overflow");
    out = (int64_t)result;
}

static int64_t checkedInt(i128 value) {
    if (value < i128(LLONG_MIN) || value > i128(LLONG_MAX))
        panicHere("integer overflow");
    return (int64_t)value;
}

static int64_t checkedFloatToInt(double value, const char* context) {
    // Every finite double in [-2^63, 2^63) has a defined conversion target;
    // INT64_MAX rounds to 2^63 as a double, so the upper comparison must be
    // exclusive. Reject NaN/infinity and out-of-range values before the C++
    // conversion, whose behavior is undefined outside the destination range.
    constexpr double kMin = -0x1p63;
    constexpr double kUpper = 0x1p63;
    if (!std::isfinite(value) || value < kMin || value >= kUpper)
        panicHere(std::string(context) + ": integer value out of range");
    return static_cast<int64_t>(value);
}

static uint64_t checkedBigIntShift(int64_t count, const char* op) {
    constexpr uint64_t kMaxBigIntShiftBits = 1u << 24; // 2 Mi bits / 2 MiB limbs
    if (count < 0 || static_cast<uint64_t>(count) > kMaxBigIntShiftBits)
        panicHere(std::string("'") + op + "' shift count exceeds 16777216 bits");
    return static_cast<uint64_t>(count);
}

static std::vector<std::string> splitDots(const std::string& dotted) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        size_t dot = dotted.find('.', start);
        parts.push_back(dotted.substr(start, dot == std::string::npos
                                                ? std::string::npos
                                                : dot - start));
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return parts;
}

static std::string stripUnderscores(const std::string& s) {
    std::string o;
    for (char c : s)
        if (c != '_') o += c;
    return o;
}

static int64_t parseIntText(const std::string& raw) {
    std::string t = stripUnderscores(raw);
    int base = 10;
    if (t.size() > 2 && t[0] == '0') {
        char p = (char)tolower(t[1]);
        if (p == 'x') { base = 16; t = t.substr(2); }
        else if (p == 'b') { base = 2; t = t.substr(2); }
        else if (p == 'o') { base = 8; t = t.substr(2); }
    }
    return strtoll(t.c_str(), nullptr, base);
}

// Decodes lexer escape sequences (\n \t \r \\ \' \" \0 \xHH \u{HEX}).
// Shared implementation lives in escapes.h (used by tree-walker and VM emitter).

// ---------------------------------------------------------------------------
// value rendering
// ---------------------------------------------------------------------------

static std::string escapeStr(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'"; break;
            default:   out += c;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// M6 numeric types: complex (rectangular, backed by std::complex<double>) and
// decimal (arbitrary-precision sign/mantissa/exponent; exact +,-,* and a
// precision-bounded division). Helpers live here so both the string formatters
// and the operator/eval paths share them.
// ---------------------------------------------------------------------------
static std::string fmtDouble(double d);

// Decimal canonical form: mant holds ASCII digits (no sign, no dot), value is
// sign * mant * 10^exp. Zero is mant "0", exp 0, dneg false.
static Value decNorm(std::string mant, int64_t exp, bool dneg) {
    size_t i = 0;
    while (i + 1 < mant.size() && mant[i] == '0') ++i;
    if (i) mant.erase(0, i);
    if (mant.empty()) mant = "0";
    if (mant == "0") { exp = 0; dneg = false; }
    return Value::decimalNum(std::move(mant), exp, dneg);
}

// Parse a signed digit string produced by bignum::Big::toString().
static Value decFromSigned(std::string digits, int64_t exp) {
    bool dneg = false;
    if (!digits.empty() && (digits[0] == '-' || digits[0] == '+')) {
        dneg = digits[0] == '-';
        digits.erase(0, 1);
    }
    return decNorm(std::move(digits), exp, dneg);
}

static Value decParse(const std::string& in) {
    std::string s = in;
    bool dneg = false;
    size_t p = 0;
    while (p < s.size() && std::isspace((unsigned char)s[p])) ++p;
    if (p < s.size() && (s[p] == '+' || s[p] == '-')) {
        dneg = s[p] == '-';
        ++p;
    }
    std::string digits;
    int64_t frac = 0;
    bool seenDot = false, hasE = false;
    for (; p < s.size(); ++p) {
        char c = s[p];
        if (c == '.') {
            if (seenDot) panicHere("decimal: invalid literal");
            seenDot = true;
        } else if (c == 'e' || c == 'E') {
            hasE = true;
            ++p;
            break;
        } else if (std::isdigit((unsigned char)c)) {
            digits.push_back(c);
            if (seenDot) ++frac;
        } else {
            panicHere("decimal: invalid literal");
        }
    }
    int64_t e = 0;
    if (hasE) {
        bool eneg = false;
        if (p < s.size() && (s[p] == '+' || s[p] == '-')) {
            eneg = s[p] == '-';
            ++p;
        }
        if (p >= s.size()) panicHere("decimal: invalid exponent");
        for (; p < s.size(); ++p) {
            if (!std::isdigit((unsigned char)s[p]))
                panicHere("decimal: invalid exponent");
            e = e * 10 + (s[p] - '0');
        }
        if (eneg) e = -e;
    }
    if (digits.empty()) panicHere("decimal: invalid literal");
    return decNorm(digits, e - frac, dneg);
}

static std::string decToString(const Value& v) {
    const std::string& m = v.mant;
    std::string out;
    if (v.exp >= 0) {
        out = m + std::string((size_t)v.exp, '0');
    } else {
        int64_t frac = -v.exp;
        if ((int64_t)m.size() > frac)
            out = m.substr(0, m.size() - (size_t)frac) + "." +
                  m.substr(m.size() - (size_t)frac);
        else
            out = "0." + std::string((size_t)(frac - (int64_t)m.size()), '0') +
                  m;
    }
    if (v.dneg) out = "-" + out;
    return out;
}

static Value decAdd(const Value& x, const Value& y) {
    int64_t e = std::min(x.exp, y.exp);
    std::string xm = x.mant + std::string((size_t)(x.exp - e), '0');
    std::string ym = y.mant + std::string((size_t)(y.exp - e), '0');
    bignum::Big a = bignum::fromStr((x.dneg ? "-" : "") + xm);
    bignum::Big b = bignum::fromStr((y.dneg ? "-" : "") + ym);
    return decFromSigned(a.add(b).toString(), e);
}

static Value decNeg(const Value& v) {
    Value r = v;
    if (r.mant != "0") r.dneg = !r.dneg;
    return r;
}

static Value decSub(const Value& x, const Value& y) { return decAdd(x, decNeg(y)); }

static Value decMul(const Value& x, const Value& y) {
    bignum::Big a = bignum::fromStr((x.dneg ? "-" : "") + x.mant);
    bignum::Big b = bignum::fromStr((y.dneg ? "-" : "") + y.mant);
    return decFromSigned(a.mul(b).toString(), x.exp + y.exp);
}

static int decCmp(const Value& x, const Value& y) {
    bool xz = x.mant == "0", yz = y.mant == "0";
    if (xz && yz) return 0;
    if (x.dneg != y.dneg) return x.dneg ? -1 : 1;
    int64_t e = std::min(x.exp, y.exp);
    std::string xm = x.mant + std::string((size_t)(x.exp - e), '0');
    std::string ym = y.mant + std::string((size_t)(y.exp - e), '0');
    int c;
    if (xm.size() != ym.size()) c = xm.size() < ym.size() ? -1 : 1;
    else if (xm < ym) c = -1;
    else if (xm > ym) c = 1;
    else c = 0;
    return x.dneg ? -c : c;
}

// Round `digits` (no sign) with exponent `exp` to `prec` significant digits
// using half-up rounding.
static Value decRoundSig(std::string digits, int64_t exp, bool dneg, int prec) {
    if ((int64_t)digits.size() <= prec)
        return decNorm(std::move(digits), exp, dneg);
    int64_t drop = (int64_t)digits.size() - prec;
    bool roundUp = digits[(size_t)prec] >= '5';
    std::string keep = digits.substr(0, (size_t)prec);
    if (roundUp) {
        int i = (int)keep.size() - 1;
        for (; i >= 0; --i) {
            if (keep[(size_t)i] == '9') keep[(size_t)i] = '0';
            else { keep[(size_t)i] += 1; break; }
        }
        if (i < 0) { keep = "1" + keep; ++drop; }
    }
    // drop insignificant trailing zeros (the value is unchanged) so 1/4 reads
    // as 0.25 rather than 0.2500...0.
    while (keep.size() > 1 && keep.back() == '0') { keep.pop_back(); ++drop; }
    return decNorm(std::move(keep), exp + drop, dneg);
}

static Value decDiv(const Value& x, const Value& y) {
    if (y.mant == "0") panicHere("decimal division by zero");
    if (x.mant == "0") return decNorm("0", 0, false);
    const int prec = 28;
    int64_t K = (int64_t)prec + (int64_t)y.mant.size();
    bignum::Big scale = bignum::fromI64(10).pow((uint64_t)K);
    bignum::Big a = bignum::fromStr(x.mant);
    bignum::Big b = bignum::fromStr(y.mant);
    bignum::Big q = a.mul(scale).div(b);
    return decRoundSig(q.toString(), x.exp - y.exp - K, x.dneg ^ y.dneg, prec);
}

static Value decPowInt(const Value& base, int64_t e) {
    bool neg = e < 0;
    uint64_t ue = neg ? (uint64_t)(-(e + 1)) + 1 : (uint64_t)e;
    bignum::Big r = bignum::fromStr(base.mant).pow(ue);
    Value out = decFromSigned(r.toString(), base.exp * (int64_t)ue);
    if (base.dneg && (ue & 1)) out.dneg = !out.dneg;
    if (neg) {
        Value one = decNorm("1", 0, false);
        return decDiv(one, out);
    }
    return out;
}

static Value decFromDouble(double x) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.17g", x);
    return decParse(buf);
}

static double decToDouble(const Value& v) { return std::stod(decToString(v)); }

static int64_t decToI64Trunc(const Value& v) {
    bignum::Big m = bignum::fromStr(v.mant);
    if (v.exp >= 0) {
        m = m.mul(bignum::fromI64(10).pow((uint64_t)v.exp));
    } else {
        int64_t drop = -v.exp;
        bignum::Big p10 = bignum::fromI64(10).pow((uint64_t)drop);
        m.limbs = bignum::divmodMag(m.limbs, p10.limbs).first;
    }
    std::string s = m.toString();
    if (v.dneg && s != "0") s = "-" + s;
    try {
        return std::stoll(s);
    } catch (...) {
        panicHere("decimal: integer value out of range");
    }
    return 0;
}

static Value decQuantize(const Value& x, int64_t targetExp) {
    if (x.mant == "0")
        return decNorm("0", targetExp, false);
    if (x.exp >= targetExp)
        return decNorm(x.mant + std::string((size_t)(x.exp - targetExp), '0'),
                       targetExp, x.dneg);
    int64_t drop = targetExp - x.exp;
    bignum::Big m = bignum::fromStr(x.mant);
    bignum::Big p10 = bignum::fromI64(10).pow((uint64_t)drop);
    auto qr = bignum::divmodMag(m.limbs, p10.limbs);
    bignum::Big q;
    q.limbs = qr.first;
    bignum::Big r;
    r.limbs = qr.second;
    bignum::Big two;
    two.limbs = bignum::fromInt(2);
    if (r.mul(two).cmpAbs(p10) >= 0)
        q.limbs = bignum::addMag(q.limbs, bignum::fromInt(1));
    return decNorm(q.toString(), targetExp, x.dneg);
}

static Value decTruncValue(const Value& x) {
    if (x.exp >= 0) return x;
    int64_t drop = -x.exp;
    bignum::Big m = bignum::fromStr(x.mant);
    bignum::Big p10 = bignum::fromI64(10).pow(static_cast<uint64_t>(drop));
    auto qr = bignum::divmodMag(m.limbs, p10.limbs);
    bignum::Big q; q.limbs = std::move(qr.first);
    return decFromSigned((x.dneg ? "-" : "") + q.toString(), 0);
}

static Value decFloorValue(const Value& x) {
    Value t = decTruncValue(x);
    if (x.dneg && decCmp(x, t) != 0) return decSub(t, decNorm("1", 0, false));
    return t;
}

static Value decCeilValue(const Value& x) {
    Value t = decTruncValue(x);
    if (!x.dneg && decCmp(x, t) != 0) return decAdd(t, decNorm("1", 0, false));
    return t;
}

// BigFloat uses MPFR for true binary arbitrary precision. Values are stored as
// decimal text so Value remains trivially copyable at the interpreter boundary;
// each operation materializes MPFR temporaries at the larger operand precision.
static uint32_t bfPrecision(const Value& v) {
    return v.k == VK::BigFloat && v.bfPrec ? v.bfPrec : 128;
}

static std::string bfText(mpfr_srcptr x) {
    if (mpfr_nan_p(x)) return "nan";
    if (mpfr_inf_p(x)) return mpfr_sgn(x) < 0 ? "-inf" : "inf";
    if (mpfr_zero_p(x)) return mpfr_signbit(x) ? "-0" : "0";
    mpfr_exp_t e = 0;
    char* raw = mpfr_get_str(nullptr, &e, 10, 0, x, MPFR_RNDN);
    if (!raw) panicHere("big_float: formatting failed");
    std::string digits(raw);
    mpfr_free_str(raw);
    bool neg = !digits.empty() && digits[0] == '-';
    if (neg) digits.erase(0, 1);
    std::string out;
    if (digits.size() == 1) out = digits;
    else out = digits.substr(0, 1) + "." + digits.substr(1);
    out += "e" + std::to_string(static_cast<long long>(e) - 1);
    return neg ? "-" + out : out;
}

static Value bfFromText(const std::string& text, uint32_t prec = 128) {
    mpfr_t x;
    mpfr_init2(x, prec);
    if (mpfr_set_str(x, text.c_str(), 10, MPFR_RNDN) != 0) {
        mpfr_clear(x);
        panicHere("big_float: invalid literal");
    }
    std::string out = bfText(x);
    mpfr_clear(x);
    return Value::bigFloatNum(std::move(out), prec);
}

static std::string numericText(const Value& v) {
    if (v.k == VK::Str) return v.s;
    if (v.k == VK::BigFloat) return v.bf;
    if (v.k == VK::Int) return std::to_string(v.i);
    if (v.k == VK::Float) { char b[64]; snprintf(b, sizeof b, "%.17g", v.d); return b; }
    if (v.k == VK::Decimal) return decToString(v);
    if (v.k == VK::Rational) return std::to_string(v.num) + "/" + std::to_string(v.den);
    if (v.k == VK::BigInt) {
        bignum::Big b; b.neg = v.neg;
        if (v.limbs) b.limbs = *v.limbs;
        return b.toString();
    }
    panicHere("big_float: unsupported operand");
    return "0";
}

static void bfSet(mpfr_t out, const Value& v) {
    std::string text = numericText(v);
    if (v.k == VK::Rational) {
        mpfr_set_sj(out, v.num, MPFR_RNDN);
        mpfr_div_si(out, out, static_cast<long>(v.den), MPFR_RNDN);
        return;
    }
    if (mpfr_set_str(out, text.c_str(), 10, MPFR_RNDN) != 0)
        panicHere("big_float: invalid operand");
}

static Value bfBinary(const Value& a, const Value& b, char op) {
    uint32_t p = std::max(bfPrecision(a), bfPrecision(b));
    mpfr_t x, y, z;
    mpfr_inits2(p, x, y, z, (mpfr_ptr)0);
    bfSet(x, a); bfSet(y, b);
    switch (op) {
        case '+': mpfr_add(z, x, y, MPFR_RNDN); break;
        case '-': mpfr_sub(z, x, y, MPFR_RNDN); break;
        case '*': mpfr_mul(z, x, y, MPFR_RNDN); break;
        case '/':
            if (mpfr_zero_p(y)) { mpfr_clears(x, y, z, (mpfr_ptr)0); panicHere("big_float: division by zero"); }
            mpfr_div(z, x, y, MPFR_RNDN); break;
        case '^': mpfr_pow(z, x, y, MPFR_RNDN); break;
        default: mpfr_clears(x, y, z, (mpfr_ptr)0); panicHere("big_float: unsupported operator");
    }
    std::string text = bfText(z);
    mpfr_clears(x, y, z, (mpfr_ptr)0);
    return Value::bigFloatNum(std::move(text), p);
}

static Value bfUnary(const Value& a, const char* op) {
    uint32_t p = bfPrecision(a);
    mpfr_t x, z;
    mpfr_inits2(p, x, z, (mpfr_ptr)0);
    bfSet(x, a);
    if (!strcmp(op, "sqrt")) mpfr_sqrt(z, x, MPFR_RNDN);
    else if (!strcmp(op, "ln") || !strcmp(op, "log")) mpfr_log(z, x, MPFR_RNDN);
    else if (!strcmp(op, "exp")) mpfr_exp(z, x, MPFR_RNDN);
    else if (!strcmp(op, "sin")) mpfr_sin(z, x, MPFR_RNDN);
    else if (!strcmp(op, "cos")) mpfr_cos(z, x, MPFR_RNDN);
    else if (!strcmp(op, "tan")) mpfr_tan(z, x, MPFR_RNDN);
    else if (!strcmp(op, "abs")) mpfr_abs(z, x, MPFR_RNDN);
    else { mpfr_clears(x, z, (mpfr_ptr)0); panicHere("big_float: unsupported method"); }
    std::string text = bfText(z);
    mpfr_clears(x, z, (mpfr_ptr)0);
    return Value::bigFloatNum(std::move(text), p);
}

static int bfCompare(const Value& a, const Value& b) {
    uint32_t p = std::max(bfPrecision(a), bfPrecision(b));
    mpfr_t x, y;
    mpfr_inits2(p, x, y, (mpfr_ptr)0);
    bfSet(x, a); bfSet(y, b);
    int c = mpfr_cmp(x, y);
    mpfr_clears(x, y, (mpfr_ptr)0);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

static std::string fmtComplex(const Value& v) {
    std::string re = fmtDouble(v.re);
    std::string im = fmtDouble(std::fabs(v.im));
    return "(" + re + (v.im < 0 ? "-" : "+") + im + "i)";
}

[[maybe_unused]] static bool isCplxOperand(const Value& v) {
    return v.k == VK::Complex || v.k == VK::Int || v.k == VK::Float ||
           v.k == VK::Rational;
}

static std::complex<double> toCplx(const Value& v) {
    if (v.k == VK::Complex) return {v.re, v.im};
    if (v.k == VK::Int) return {(double)v.i, 0.0};
    if (v.k == VK::Float) return {v.d, 0.0};
    if (v.k == VK::Rational) return {(double)v.num / (double)v.den, 0.0};
    panicHere("complex: unsupported operand");
    return {};
}

static Value fromCplx(const std::complex<double>& z) {
    return Value::complexNum(z.real(), z.imag());
}

std::string repr(const Value& v);

static std::string fmtDouble(double d) {
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "inf" : "-inf";
    for (int prec = 15; prec <= 17; ++prec) {
        char buf[64];
        snprintf(buf, sizeof buf, "%.*g", prec, d);
        if (strtod(buf, nullptr) == d) {
            std::string r(buf);
            if (r.find('.') == std::string::npos &&
                r.find('e') == std::string::npos)
                r += ".0";
            return r;
        }
    }
    return std::to_string(d);
}

// POWER_PLAN §5: `pat.error` dynamic error (anyhow-style). An Error is a
// struct value with fields:
//   msg    (Str) - this layer's Display message
//   source (any) - the next cause (an Error struct) or none
//   origin (any) - the wrapped concrete value for downcast/is, or none
std::string toStr(const Value& v);   // forward decl (defined below)
static const char* kErrorType = "error.Error";
static bool isErrorStruct(const std::string& tn) {
    return tn == kErrorType || tn == "error.Error" || tn == "Error";
}
static Value mkError(std::string msg, Value source, Value origin) {
    Value v = Value::structV(kErrorType);
    v.fields.emplace_back("msg", Value::str(std::move(msg)));
    v.fields.emplace_back("source", std::move(source));
    v.fields.emplace_back("origin", std::move(origin));
    Value frames = Value::list();
    for (const auto& frame : g_panicFrames)
        frames.vec->push_back(Value::str(frame));
    v.fields.emplace_back("backtrace", std::move(frames));
    return v;
}
// True when v is a pat.error Error built by mkError (precise: not a user
// struct that merely happens to be named "Error").
static bool isPatError(const Value& v) {
    if (v.k == VK::Struct) return v.typeName == kErrorType;
    if (v.k == VK::Heap && v.heap) return v.heap->typeName == kErrorType;
    return false;
}

// POWER_PLAN §5.3: enums annotated `@[derive(Error)]`, registered at load time
// so the free function toStr() can render their Display without Interpreter
// state. Value: enum type name -> its EnumDef AST (for variant @[error("…")]).
static std::unordered_map<std::string, const ast::Stmt*> g_errDerivedEnums;

static bool decoratorDerivesError(const ast::Decorator& d) {
    if (d.name != "derive") return false;
    for (const auto& a : d.args)
        if (a.value && a.value->kind == ast::ExKind::Ident && a.value->text == "Error")
            return true;
    return false;
}
static void registerEnumDerive(const ast::Stmt& s) {
    for (const auto& d : s.decorators)
        if (decoratorDerivesError(d)) { g_errDerivedEnums[s.name] = &s; return; }
}

static bool decoratorDerives(const ast::Stmt& s, const std::string& trait) {
    auto canonical = [](const std::string& name) {
        if (name == "repr") return std::string("Repr");
        if (name == "eq") return std::string("Eq");
        if (name == "clone") return std::string("Clone");
        return name;
    };
    for (const auto& d : s.decorators) {
        if (d.name != "derive") continue;
        for (const auto& a : d.args)
            if (a.value && a.value->kind == ast::ExKind::Ident &&
                canonical(a.value->text) == trait)
                return true;
    }
    return false;
}

static bool decoratorIsRecord(const ast::Stmt& s) {
    for (const auto& d : s.decorators)
        if (!d.bracket && d.name == "record") return true;
    return false;
}

// Minimal `@[derive(Error)]` Display (thiserror): render the variant's
// `@[error("…")]` template — `{field}`, `{0}`, `{field:?}`, `{{`/`}}` — or, for
// `@[error(transparent)]`, delegate to the sole field's Display.
static std::string deriveErrorDisplay(const Value& v, const ast::Stmt* en) {
    const ast::Variant* var = nullptr;
    for (const auto& vr : en->variants)
        if (vr.name == v.variant) { var = &vr; break; }
    if (!var) return repr(v);
    std::string tmpl;
    bool transparent = false, found = false;
    for (const auto& d : var->decorators) {
        if (d.name != "error") continue;
        for (const auto& a : d.args)
            if (a.value && a.value->kind == ast::ExKind::Ident &&
                a.value->text == "transparent")
                transparent = true;
        if (!d.args.empty() && d.args[0].value &&
            d.args[0].value->kind == ast::ExKind::Str) {
            tmpl = d.args[0].value->text;
            found = true;
        }
    }
    if (transparent) return v.payload.empty() ? repr(v) : toStr(v.payload[0]);
    if (!found) return repr(v);

    auto fieldAt = [&](const std::string& spec, bool& dbg) -> const Value* {
        dbg = false;
        std::string key = spec;
        if (key.size() > 2 && key[key.size() - 2] == ':' && key.back() == '?') {
            dbg = true;
            key = key.substr(0, key.size() - 2);
        }
        if (key.empty()) return nullptr;
        long idx = -1;
        bool numeric = key.find_first_not_of("0123456789") == std::string::npos;
        if (numeric) idx = std::stol(key);
        else {
            for (size_t i = 0; i < var->payload.size(); ++i)
                if (var->payload[i].name == key) { idx = (long)i; break; }
        }
        if (idx < 0 || (size_t)idx >= v.payload.size()) return nullptr;
        return &v.payload[(size_t)idx];
    };

    std::string out;
    for (size_t i = 0; i < tmpl.size();) {
        if (tmpl[i] == '{' && i + 1 < tmpl.size() && tmpl[i + 1] == '{') {
            out += '{'; i += 2; continue;
        }
        if (tmpl[i] == '}' && i + 1 < tmpl.size() && tmpl[i + 1] == '}') {
            out += '}'; i += 2; continue;
        }
        if (tmpl[i] == '{') {
            size_t close = tmpl.find('}', i);
            if (close == std::string::npos) { out += tmpl[i]; ++i; continue; }
            bool dbg = false;
            const Value* fv = fieldAt(tmpl.substr(i + 1, close - i - 1), dbg);
            if (fv) out += dbg ? repr(*fv) : toStr(*fv);
            i = close + 1;
            continue;
        }
        out += tmpl[i];
        ++i;
    }
    return out;
}
static const Value* structField(const Value& v, const std::string& n) {
    const std::vector<std::pair<std::string, Value>>* fs = nullptr;
    if (v.k == VK::Struct) fs = &v.fields;
    else if (v.k == VK::Heap && v.heap) fs = &v.heap->fields;
    if (fs)
        for (const auto& f : *fs)
            if (f.first == n) return &f.second;
    return nullptr;
}
static const Value* dictField(const Value& v, const std::string& n) {
    if (v.k != VK::Dict || !v.map) return nullptr;
    Value key = Value::str(n);
    for (const auto& kv : *v.map)
        if (valEq(kv.first, key)) return &kv.second;
    return nullptr;
}
static std::string errorFieldStr(const Value& v, const std::string& n) {
    const Value* f = structField(v, n);
    return f ? toStr(*f) : std::string();
}
// anyhow `{:#}` Display: "top: cause1: cause2" walking the source chain.
static std::string errorChainStr(const Value& v) {
    std::string out;
    const Value* cur = &v;
    bool first = true;
    while (cur && isErrorStruct(cur->typeName)) {
        if (!first) out += ": ";
        out += errorFieldStr(*cur, "msg");
        first = false;
        const Value* src = structField(*cur, "source");
        cur = (src && isErrorStruct(src->typeName)) ? src : nullptr;
    }
    return out;
}

// `.context(c)` on a result: ok passes through; err gets `c` pushed on top of
// the cause chain as a new Error layer (anyhow Context). A raw (non-Error) err
// payload is first wrapped in an Error so it can be a source.
static Value errorWithContext(const Value& r, const std::string& ctx) {
    if (r.k != VK::Result) return r;
    if (r.variant == "ok") return r;
    Value payload = r.payload.empty() ? Value::none() : r.payload[0];
    if (payload.k == VK::Struct && isErrorStruct(payload.typeName)) {
        const Value* origin = structField(payload, "origin");
        return Value::resultErr(
            mkError(ctx, payload, origin ? *origin : Value::none()));
    }
    Value inner = mkError(toStr(payload), Value::none(), payload);
    return Value::resultErr(mkError(ctx, inner, payload));
}

// Decode UTF-8 one scalar at a time. Malformed input consumes one byte and
// yields U+FFFD, matching Go's utf8.DecodeRune and Rust's lossy string path.
static std::vector<char32_t> decodeUtf8Lossy(const std::string& s) {
    std::vector<char32_t> out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        char32_t cp = 0;
        size_t n = 1;
        bool valid = true;
        if (b0 < 0x80) {
            cp = b0;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            n = 2;
            if (i + n <= s.size()) {
                const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
                valid = (b1 & 0xC0) == 0x80;
                cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
            } else valid = false;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            n = 3;
            if (i + n <= s.size()) {
                const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
                const uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
                valid = (b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
                        !(b0 == 0xE0 && b1 < 0xA0) &&
                        !(b0 == 0xED && b1 >= 0xA0);
                cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) |
                     (b2 & 0x3F);
            } else valid = false;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            n = 4;
            if (i + n <= s.size()) {
                const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
                const uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
                const uint8_t b3 = static_cast<uint8_t>(s[i + 3]);
                valid = (b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
                        (b3 & 0xC0) == 0x80 &&
                        !(b0 == 0xF0 && b1 < 0x90) &&
                        !(b0 == 0xF4 && b1 > 0x8F);
                cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) |
                     ((b2 & 0x3F) << 6) | (b3 & 0x3F);
            } else valid = false;
        } else valid = false;
        out.push_back(valid ? cp : 0xFFFD);
        i += valid ? n : 1;
    }
    return out;
}

std::string toStr(const Value& v) {
    switch (v.k) {
        case VK::None:   return "none";
        case VK::Bool:   return v.b ? "true" : "false";
        case VK::Int:    return std::to_string(v.i);
        case VK::Char: {
            // encode the unicode codepoint as UTF-8 (avoids MSVC wchar_t
            // warnings from wctomb).
            std::string s;
            uint32_t cp = (uint32_t)v.ch;
            if (!kirn::isUnicodeScalar(v.ch)) cp = 0xFFFD;
            if (cp < 0x80) {
                s.push_back((char)cp);
            } else if (cp < 0x800) {
                s.push_back((char)(0xC0 | (cp >> 6)));
                s.push_back((char)(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                s.push_back((char)(0xE0 | (cp >> 12)));
                s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                s.push_back((char)(0x80 | (cp & 0x3F)));
            } else {
                s.push_back((char)(0xF0 | (cp >> 18)));
                s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                s.push_back((char)(0x80 | (cp & 0x3F)));
            }
            return s;
        }
        case VK::Float:
            return fmtDouble(v.d);
        case VK::Rational: {
            return std::to_string(v.num) + "/" + std::to_string(v.den);
        }
        case VK::BigInt: {
            bignum::Big b;
            b.neg = v.neg;
            if (v.limbs) b.limbs = *v.limbs;
            return b.toString();
        }
        case VK::Complex: return fmtComplex(v);
        case VK::Decimal: return decToString(v);
        case VK::BigFloat: return v.bf;
        case VK::Str:    return v.s;
        case VK::Symbol: return v.s;
        case VK::Slice:
            return "slice(" + (v.sliceHasLo ? std::to_string(v.lo) : "none") +
                   ", " + (v.sliceHasHi ? std::to_string(v.hi) : "none") +
                   ", " + (v.sliceHasStep ? std::to_string(v.step) : "none") + ")";
        case VK::Ellipsis: return "ellipsis";
        case VK::Module: {
            // A module / type-reference value. `toStr` and `repr` would call
            // each other forever on this kind, so name it here (POWER_PLAN §3
            // exposes type references via `reflect.type_ref`).
            static const char* prefixes[] = {"__struct__:", "__enum__:",
                                             "__trait__:", "__loaded__:"};
            for (const char* p : prefixes) {
                size_t n = std::strlen(p);
                if (v.typeName.rfind(p, 0) == 0) return v.typeName.substr(n);
            }
            return v.typeName;
        }
        case VK::Struct:
            // pat.error: print(e) shows the Display chain, not the raw struct.
            if (isErrorStruct(v.typeName)) return errorChainStr(v);
            return repr(v);
        case VK::EnumV: {
            // POWER_PLAN §5.3: `@[derive(Error)]` enums print their @[error(…)]
            // Display; every other enum keeps the repr form.
            auto it = g_errDerivedEnums.find(v.typeName);
            if (it != g_errDerivedEnums.end()) return deriveErrorDisplay(v, it->second);
            return repr(v);
        }
        // `toStr`'s default delegates to `repr`, whose default delegates back
        // here, so a kind neither enumerates recursed until the stack blew
        // (`print(<fn|chan|task|timer|…>)` segfaulted). Every remaining value
        // kind is listed below, which makes both delegations terminate.
        case VK::Fn:
            return v.lam ? "<lambda>"
                         : (v.fn && !v.fn->name.empty() ? "<fn " + v.fn->name + ">"
                                                        : "<fn>");
        case VK::Builtin:   return "<builtin>";
        case VK::Chan:      return "<chan>";
        case VK::ThreadH:   return "<task>";
        case VK::Timer:     return "<timer>";
        case VK::File:      return "<file>";
        case VK::Sqlite:    return "<sqlite>";
        case VK::Arena:     return "<arena>";
        case VK::Ptr:       return "<ptr>";
        case VK::FfiHandle: return "<ffi-handle>";
        case VK::Mutex:     return "<mutex>";
        case VK::RwMutex:   return "<rwmutex>";
        case VK::WaitGroup: return "<waitgroup>";
        case VK::Once:      return "<once>";
        case VK::Cond:      return "<cond>";
        case VK::Atomic:    return "<atomic>";
        case VK::Barrier:   return "<barrier>";
        case VK::Semaphore: return "<semaphore>";
        case VK::Weak:      return "<weak>";
        default:         return repr(v);
    }
}

static bool isBuffer(const Value& v) {
    return v.k == VK::Bytes || v.k == VK::ByteArray || v.k == VK::View;
}

// Raw bytes behind a buffer value. VK::Bytes is immutable (`s`); bytearray and
// views share a mutable buffer (`bstr`), with a view narrowed by off/len.
static std::string bytesData(const Value& v) {
    if (v.k == VK::ByteArray) return v.bstr ? *v.bstr : std::string();
    if (v.k == VK::View)
        return v.bstr ? v.bstr->substr(v.voff, v.vlen) : std::string();
    if (v.k == VK::Bytes) return v.s;
    return std::string();
}

static constexpr int kReprMaxDepth = 128;

static std::string reprImpl(const Value& v, std::set<const void*>& active,
                            int depth) {
    // Identity tracking handles cycles; a depth cap also protects rendering of
    // huge acyclic graphs from exhausting the C++ call stack or producing an
    // unbounded diagnostic/print string.
    if (depth >= kReprMaxDepth) return "...";
    auto escBytes = [](const std::string& s) {
        std::string o = "b'";
        for (unsigned char c : s) {
            if (c >= 0x20 && c < 0x7f && c != '\\' && c != '\'') {
                o += (char)c;
            } else {
                char b[6];
                snprintf(b, sizeof b, "\\x%02x", c);
                o += b;
            }
        }
        return o + "'";
    };
    switch (v.k) {
        case VK::Str: return "'" + escapeStr(v.s) + "'";
        case VK::Symbol: return ":" + v.s;
        case VK::Slice: return toStr(v);
        case VK::Ellipsis: return "...";
        case VK::Bytes: return escBytes(v.s);
        case VK::ByteArray: return "bytearray(" + escBytes(v.bstr ? *v.bstr : std::string()) + ")";
        case VK::View: return "memoryview(" + escBytes(bytesData(v)) + ")";
        case VK::List: {
            if (!v.vec) return "[]";
            if (!active.insert(v.vec.get()).second) return "[...]";
            std::string o = "[";
            for (size_t i = 0; i < v.vec->size(); ++i)
                o += (i ? ", " : "") + reprImpl((*v.vec)[i], active, depth + 1);
            active.erase(v.vec.get());
            return o + "]";
        }
        case VK::Tuple: {
            if (!v.vec) return "()";
            if (!active.insert(v.vec.get()).second) return "(...)";
            std::string o = "(";
            for (size_t i = 0; i < v.vec->size(); ++i)
                o += (i ? ", " : "") + reprImpl((*v.vec)[i], active, depth + 1);
            if (v.vec->size() == 1) o += ",";
            active.erase(v.vec.get());
            return o + ")";
        }
        case VK::Set: {
            if (!v.vec) return "{}";
            if (!active.insert(v.vec.get()).second) return "{...}";
            std::string o = "{";
            for (size_t i = 0; i < v.vec->size(); ++i)
                o += (i ? ", " : "") + reprImpl((*v.vec)[i], active, depth + 1);
            active.erase(v.vec.get());
            return o + "}";
        }
        case VK::Dict: {
            if (!v.map) return "{}";
            if (!active.insert(v.map.get()).second) return "{...}";
            std::string o = "{";
            for (size_t i = 0; i < v.map->size(); ++i)
                o += (i ? ", " : "") + reprImpl((*v.map)[i].first, active, depth + 1) + ": " +
                     reprImpl((*v.map)[i].second, active, depth + 1);
            active.erase(v.map.get());
            return o + "}";
        }
        case VK::Range:
            return std::to_string(v.lo) + (v.inclusive ? "..=" : "..") +
                   std::to_string(v.hi) + (v.step == 1 ? "" : " step " +
                   std::to_string(v.step));
        case VK::Deque: {
            if (!v.vec) return "deque([])";
            if (!active.insert(v.vec.get()).second) return "deque([...])";
            std::string o = "deque([";
            for (size_t i = 0; i < v.vec->size(); ++i)
                o += (i ? ", " : "") + reprImpl((*v.vec)[i], active, depth + 1);
            active.erase(v.vec.get());
            o += "]";
            if (v.i >= 0) o += ", maxlen=" + std::to_string(v.i);
            return o + ")";
        }
        case VK::Counter: {
            if (!v.map) return "Counter({})";
            if (!active.insert(v.map.get()).second) return "Counter({...})";
            std::string o = "Counter({";
            bool first = true;
            for (auto& kv : *v.map) {
                if (kv.second.k == VK::Int && kv.second.i == 0) continue;
                if (!first) o += ", ";
                first = false;
                o += reprImpl(kv.first, active, depth + 1) + ": " +
                     reprImpl(kv.second, active, depth + 1);
            }
            active.erase(v.map.get());
            return o + "})";
        }
        case VK::Struct: {
            std::string o = v.typeName + "(";
            for (size_t i = 0; i < v.fields.size(); ++i)
                o += (i ? ", " : "") + v.fields[i].first + ": " +
                     reprImpl(v.fields[i].second, active, depth + 1);
            return o + ")";
        }
        case VK::Heap: {
            if (!v.heap) return "new <unknown>()";
            if (!active.insert(v.heap.get()).second) return "<cycle>";
            std::string o = "new " + v.heap->typeName + "(";
            auto& f = v.heap->fields;
            for (size_t i = 0; i < f.size(); ++i)
                o += (i ? ", " : "") + f[i].first + ": " +
                     reprImpl(f[i].second, active, depth + 1);
            active.erase(v.heap.get());
            return o + ")";
        }
        case VK::EnumV: {
            std::string o = v.typeName + "." + v.variant;
            if (!v.payload.empty()) {
                o += "(";
                for (size_t i = 0; i < v.payload.size(); ++i)
                    o += (i ? ", " : "") + reprImpl(v.payload[i], active, depth + 1);
                o += ")";
            }
            return o;
        }
        case VK::Result:
            if (v.payload.empty())
                return v.variant == "ok" ? "ok()" : "err()";
            return v.variant == "ok"
                       ? "ok(" + reprImpl(v.payload[0], active, depth + 1) + ")"
                       : "err(" + reprImpl(v.payload[0], active, depth + 1) + ")";
        case VK::Gen: {
            if (v.genState) return "gen(<lazy>)";
            if (!v.vec) return "gen()";
            if (!active.insert(v.vec.get()).second) return "gen(...)";
            std::string o = "gen(";
            for (size_t i = 0; i < v.vec->size(); ++i)
                o += (i ? ", " : "") + reprImpl((*v.vec)[i], active, depth + 1);
            active.erase(v.vec.get());
            return o + ")";
        }
        default: return toStr(v);
    }
}

std::string repr(const Value& v) {
    std::set<const void*> active;
    return reprImpl(v, active, 0);
}

bool truthy(const Value& v) {
    switch (v.k) {
        case VK::Bool:  return v.b;
        case VK::None:  return false;
        case VK::Int:   return v.i != 0;
        case VK::Float: return v.d != 0.0;
        case VK::BigInt: return v.limbs && !v.limbs->empty();
        case VK::Complex: return v.re != 0.0 || v.im != 0.0;
        case VK::Decimal: return v.mant != "0";
        case VK::BigFloat: return v.bf != "0" && v.bf != "0e0";
        case VK::Bytes:  return !v.s.empty();
        case VK::Symbol: return true;
        case VK::Slice:
        case VK::Ellipsis: return true;
        case VK::ByteArray: return v.bstr && !v.bstr->empty();
        case VK::View:   return v.vlen != 0;
        case VK::Deque:  return v.vec && !v.vec->empty();
        case VK::Counter: {
            if (!v.map) return false;
            for (auto& kv : *v.map)
                if (kv.second.k == VK::Int && kv.second.i != 0) return true;
            return false;
        }
        default:        panicHere("condition is not a bool");
    }
}

bool Interpreter::truthyValue(const Value& v) {
    if ((v.k == VK::Struct || v.k == VK::Heap) && hasStructMethod(v, "bool")) {
        Value result = invokeMethod(v, "bool", {}, {}, globals_, 0, 0, nullptr);
        if (result.k != VK::Bool)
            panicHere("__Bool must return Bool");
        return result.b;
    }
    return truthy(v);
}

// Human-readable name of a value's runtime type (for the `type()` builtin).
static std::string typeName(const Value& v) {
    switch (v.k) {
        case VK::None:   return "none";
        case VK::Bool:   return "bool";
        case VK::Int:    return "int";
        case VK::Float:  return "float";
        case VK::BigInt: return "bigint";
        case VK::Complex: return "complex";
        case VK::Decimal: return "decimal";
        case VK::BigFloat: return "bigfloat";
        case VK::Str:    return "string";
        case VK::Symbol: return "symbol";
        case VK::Slice: return "slice";
        case VK::Ellipsis: return "ellipsis";
        case VK::Bytes:  return "bytes";
        case VK::ByteArray: return "bytearray";
        case VK::View:   return "memoryview";
        case VK::Char:   return "char";
        case VK::List:   return "list";
        case VK::Set:    return "set";
        case VK::Tuple:  return "tuple";
        case VK::Dict:   return "dict";
        case VK::Deque:  return "deque";
        case VK::Counter: return "counter";
        case VK::Range:  return "range";
        case VK::Struct: return v.typeName;
        case VK::Heap:   return v.heap ? v.heap->typeName : "heap";
        case VK::EnumV:  return v.typeName;
        case VK::Result: return "result";
        case VK::Fn:     return "fn";
        case VK::Builtin:return "builtin";
        case VK::Gen:    return "generator";
        case VK::Chan:   return "chan";
        case VK::Mutex:  return "Mutex";
        case VK::RwMutex: return "RwMutex";
        case VK::WaitGroup: return "WaitGroup";
        case VK::Once:   return "Once";
        case VK::Cond:   return "Cond";
        case VK::Atomic: return "Atomic";
        case VK::Barrier: return "Barrier";
        case VK::Semaphore: return "Semaphore";
        case VK::Module: return "module";
        case VK::Sqlite: return "sqlite";
        case VK::Ptr:    return "ptr";
        case VK::FfiHandle: return "ffi_handle";
        default:         return "value";
    }
}

// M10: coarse reflect kind — the category a value belongs to, independent of
// its concrete type name (so BigInt/Int share "int", Decimal/Float "float").
static std::string kindName(const Value& v) {
    switch (v.k) {
        case VK::Bool:   return "bool";
        case VK::Int:
        case VK::BigInt: return "int";
        case VK::Float:
        case VK::Decimal: return "float";
        case VK::BigFloat: return "float";
        case VK::Rational:return "rational";
        case VK::Complex: return "complex";
        case VK::Str:    return "string";
        case VK::Symbol: return "symbol";
        case VK::Slice: return "slice";
        case VK::Ellipsis: return "ellipsis";
        case VK::Char:   return "char";
        case VK::Bytes:  return "bytes";
        case VK::ByteArray: return "bytearray";
        case VK::View:   return "memoryview";
        case VK::List:   return "list";
        case VK::Tuple:  return "tuple";
        case VK::Set:    return "set";
        case VK::Dict:   return "dict";
        case VK::Deque:  return "deque";
        case VK::Counter:return "counter";
        case VK::Range:  return "range";
        case VK::Struct: return "struct";
        case VK::Heap:   return "struct";
        case VK::EnumV:  return "enum";
        case VK::Result: return "result";
        case VK::Fn:
        case VK::Builtin: return "function";
        case VK::Gen:    return "generator";
        case VK::None:   return "none";
        case VK::Barrier:
        case VK::Semaphore: return "sync";
        default:         return typeName(v);
    }
}

// M10: name carried by a type reference. `Point` evaluates to a module value
// tagged "__struct__:Point"; a string name is accepted directly (for the
// dynamic path); a value falls back to its own type name.
static std::string typeRefName(const Value& v) {
    if (v.k == VK::Module &&
        v.typeName.rfind("__struct__:", 0) == 0)
        return v.typeName.substr(11);
    if (v.k == VK::Module &&
        v.typeName.rfind("__enum__:", 0) == 0)
        return v.typeName.substr(9);
    if (v.k == VK::Str) return v.s;
    return typeName(v);
}

// POWER_PLAN §3: base name of a declared type as written in source. Containers
// are Name nodes ("list", "dict", "chan", ...) carrying generic args; optional
// (`T?`) unwraps to the underlying name. Returns "" for structural types.
static std::string typeBaseName(const ast::Type& t) {
    switch (t.kind) {
        case ast::TyKind::Name: return t.name;
        case ast::TyKind::Optional:
            return t.inner ? typeBaseName(*t.inner) : "";
        case ast::TyKind::Pointer:
        case ast::TyKind::Ref:
            return t.inner ? typeBaseName(*t.inner) : "";
        default: return "";
    }
}

// POWER_PLAN §3: first-level generic argument base names (`list[User]` ->
// ["User"], `dict[Str, Int]` -> ["Str", "Int"]).
static std::vector<std::string> typeGenericNames(const ast::Type& t) {
    std::vector<std::string> out;
    const ast::Type* cur = &t;
    if (cur->kind == ast::TyKind::Optional && cur->inner)
        cur = cur->inner.get();
    for (const auto& g : cur->generics)
        if (g) out.push_back(typeBaseName(*g));
    return out;
}

// POWER_PLAN §3.2: a literal attribute argument (`rename = "id"`, `skip`, …)
// as a runtime value. Only literals are meaningful for attributes; anything
// else becomes `none` so reflection never evaluates arbitrary user code.
static Value attrLiteralValue(const ast::Expr& e) {
    switch (e.kind) {
        case ast::ExKind::Str:
        case ast::ExKind::CharLit:
            return Value::str(e.text);
        case ast::ExKind::Int: {
            errno = 0;
            long long n = std::strtoll(e.text.c_str(), nullptr, 0);
            if (errno == 0) return Value::integer((int64_t)n);
            return Value::none();
        }
        case ast::ExKind::Float:
            return Value::floating(std::strtod(e.text.c_str(), nullptr));
        case ast::ExKind::Ident:
            if (e.text == "true") return Value::boolean(true);
            if (e.text == "false") return Value::boolean(false);
            if (e.text == "none") return Value::none();
            // `skip_serializing_if = is_empty` — keep the bare path name.
            return Value::str(e.text);
        case ast::ExKind::List: {
            Value out = Value::list();
            for (const auto& el : e.elems)
                if (el) out.vec->push_back(attrLiteralValue(*el));
            return out;
        }
        default:
            return Value::none();
    }
}

// Attributes as `{attrName: [{name, value}, …]}`. A list of args (rather than a
// map) preserves repeated options such as `@[serde(rename = "a", rename = "b")]`
// and keeps positional args (`name == ""`) distinct.
static Value decoratorsValue(const std::vector<ast::Decorator>& ds) {
    Value out = Value::dict();
    for (const auto& d : ds) {
        Value args = Value::list();
        for (const auto& a : d.args) {
            Value av = Value::dict();
            std::string aname = a.name;
            Value aval =
                a.value ? attrLiteralValue(*a.value) : Value::none();
            // Bare flags inside an attribute list (`@[serde(skip)]`,
            // `@[serde(untagged)]`) parse as positional ident arguments; expose
            // them as named booleans so option lookup is uniform.
            if (aname.empty() && a.value &&
                a.value->kind == ast::ExKind::Ident &&
                a.value->text != "true" && a.value->text != "false" &&
                a.value->text != "none") {
                aname = a.value->text;
                aval = Value::boolean(true);
            }
            av.map->push_back({Value::str("name"), Value::str(aname)});
            av.map->push_back({Value::str("value"), std::move(aval)});
            args.vec->push_back(std::move(av));
        }
        out.map->push_back({Value::str(d.name), std::move(args)});
    }
    return out;
}

static bool compilerBareDecorator(const ast::Decorator& d) {
    // Compiler-owned bare attributes are metadata, never runtime calls.
    // (No side effects here: this helper is used during collection and method
    // decoration filtering.)
    return !d.bracket && (d.name == "test" || d.name == "unsafe" ||
        d.name == "deprecated" || d.name == "allow" || d.name == "warn" ||
        d.name == "deny" || d.name == "record");
}

// POWER_PLAN §3.2: serde's rename_all rules, byte-for-byte the field/variant
// behaviour of serde_derive_internals::case (ASCII, like serde).
static std::string serdeCase(const std::string& s, const std::string& rule,
                             bool variant) {
    auto asciiLower = [](std::string x) {
        for (char& c : x) c = (char)std::tolower((unsigned char)c);
        return x;
    };
    auto asciiUpper = [](std::string x) {
        for (char& c : x) c = (char)std::toupper((unsigned char)c);
        return x;
    };
    auto snakeVariant = [&](const std::string& v) {
        std::string out;
        for (size_t i = 0; i < v.size(); ++i) {
            unsigned char c = (unsigned char)v[i];
            if (i > 0 && std::isupper(c)) out += '_';
            out += (char)std::tolower(c);
        }
        return out;
    };
    auto pascalField = [&](const std::string& f) {
        std::string out;
        bool cap = true;
        for (char c : f) {
            if (c == '_') {
                cap = true;
            } else if (cap) {
                out += (char)std::toupper((unsigned char)c);
                cap = false;
            } else {
                out += c;
            }
        }
        return out;
    };
    auto camelField = [&](const std::string& f) {
        std::string p = pascalField(f);
        if (!p.empty()) p[0] = (char)std::tolower((unsigned char)p[0]);
        return p;
    };
    auto kebab = [](std::string x) {
        for (char& c : x)
            if (c == '_') c = '-';
        return x;
    };
    if (rule.empty()) return s;
    if (variant) {
        if (rule == "PascalCase") return s;
        if (rule == "lowercase") return asciiLower(s);
        if (rule == "UPPERCASE") return asciiUpper(s);
        if (rule == "camelCase") {
            std::string t = s;
            if (!t.empty()) t[0] = (char)std::tolower((unsigned char)t[0]);
            return t;
        }
        if (rule == "snake_case") return snakeVariant(s);
        if (rule == "SCREAMING_SNAKE_CASE")
            return asciiUpper(snakeVariant(s));
        if (rule == "kebab-case") return kebab(snakeVariant(s));
        if (rule == "SCREAMING-KEBAB-CASE")
            return asciiUpper(kebab(snakeVariant(s)));
    } else {
        if (rule == "lowercase" || rule == "snake_case") return s;
        if (rule == "UPPERCASE") return asciiUpper(s);
        if (rule == "PascalCase") return pascalField(s);
        if (rule == "camelCase") return camelField(s);
        if (rule == "SCREAMING_SNAKE_CASE") return asciiUpper(s);
        if (rule == "kebab-case") return kebab(s);
        if (rule == "SCREAMING-KEBAB-CASE") return asciiUpper(kebab(s));
    }
    panicHere("serde: unknown rename rule '" + rule + "'");
}

// Accumulate numeric addition (int + int -> int; float involved -> float).
static void numericAdd(Value& acc, const Value& item) {
    if (acc.k == VK::Int && item.k == VK::Int) {
        acc.i += item.i;
    } else if ((acc.k == VK::Int || acc.k == VK::Float) &&
               (item.k == VK::Int || item.k == VK::Float)) {
        acc.k = VK::Float;
        acc.d = (acc.k == VK::Int ? (double)acc.i : acc.d) +
                (item.k == VK::Int ? (double)item.i : item.d);
    } else {
        panicHere("sum(): elements are not all numbers");
    }
}

// ---------------------------------------------------------------------------
// channels
// ---------------------------------------------------------------------------

// Channel payloads cross worker boundaries.  Value's ordinary copy semantics
// intentionally share mutable containers, which is useful inside one task but
// would let a sender and receiver mutate the same vector/map/heap concurrently.
// Take a graph-preserving snapshot at the channel boundary.  Runtime handles
// (channels, tasks, locks, files, etc.) remain shared synchronization points;
// mutable language data gets independent backing storage.
struct SendClone {
    std::unordered_map<const void*, std::shared_ptr<std::vector<Value>>> vecs;
    std::unordered_map<const void*, std::shared_ptr<std::vector<std::pair<Value, Value>>>> maps;
    std::unordered_map<const void*, std::shared_ptr<HeapObj>> heaps;
};

static Value cloneForSend(const Value& source, SendClone& state) {
    Value out = source;
    switch (source.k) {
        case VK::ByteArray:
            if (source.bstr) out.bstr = std::make_shared<std::string>(*source.bstr);
            break;
        case VK::View:
            if (source.bstr)
                out.bstr = std::make_shared<std::string>(*source.bstr);
            break;
        case VK::List:
        case VK::Set:
        case VK::Tuple:
        case VK::Deque:
        case VK::Gen: {
            if (!source.vec) break;
            auto it = state.vecs.find(source.vec.get());
            if (it != state.vecs.end()) {
                out.vec = it->second;
                break;
            }
            out.vec = std::make_shared<std::vector<Value>>();
            state.vecs.emplace(source.vec.get(), out.vec);
            trackValueVec(out.vec);
            out.vec->reserve(source.vec->size());
            for (const auto& item : *source.vec)
                out.vec->push_back(cloneForSend(item, state));
            break;
        }
        case VK::Dict:
        case VK::Counter: {
            if (!source.map) break;
            auto it = state.maps.find(source.map.get());
            if (it != state.maps.end()) {
                out.map = it->second;
                break;
            }
            out.map = std::make_shared<std::vector<std::pair<Value, Value>>>();
            state.maps.emplace(source.map.get(), out.map);
            trackValueMap(out.map);
            out.map->reserve(source.map->size());
            for (const auto& item : *source.map)
                out.map->push_back({cloneForSend(item.first, state),
                                    cloneForSend(item.second, state)});
            break;
        }
        case VK::Struct:
        case VK::EnumV:
        case VK::Result:
            for (auto& field : out.fields)
                field.second = cloneForSend(field.second, state);
            for (auto& item : out.payload)
                item = cloneForSend(item, state);
            break;
        case VK::Heap: {
            if (!source.heap) break;
            auto it = state.heaps.find(source.heap.get());
            if (it != state.heaps.end()) {
                out.heap = it->second;
                break;
            }
            out.heap = std::make_shared<HeapObj>();
            state.heaps.emplace(source.heap.get(), out.heap);
            registerHeapObject(out.heap);
            out.heap->typeName = source.heap->typeName;
            out.heap->weakFields = source.heap->weakFields;
            out.heap->fields.reserve(source.heap->fields.size());
            for (const auto& field : source.heap->fields)
                out.heap->fields.push_back({field.first,
                                            cloneForSend(field.second, state)});
            break;
        }
        default:
            break;
    }
    return out;
}

void ChanImpl::send(Value v) {
    SendClone clone;
    v = cloneForSend(v, clone);
    std::unique_lock<std::mutex> lk(m);
    cv.wait(lk, [&] { return closed || q.size() < cap || cap == 0; });
    if (closed) panicHere("send on closed channel");
    q.push_back(std::move(v));
    cv.notify_all();
    lk.unlock();
    notifySelectWaiters();
}

ChanImpl::Slot ChanImpl::recv() {
    std::unique_lock<std::mutex> lk(m);
    cv.wait(lk, [&] { return !q.empty() || closed; });
    if (q.empty()) return Slot{false, true, Value::none()};
    Slot s{true, false, std::move(q.front())};
    q.pop_front();
    cv.notify_all();
    return s;
}

ChanImpl::Slot ChanImpl::tryRecv() {
    std::lock_guard<std::mutex> lk(m);
    if (!q.empty()) {
        Slot s{true, false, std::move(q.front())};
        q.pop_front();
        cv.notify_all();
        return s;
    }
    return Slot{false, closed, Value::none()};
}

size_t ChanImpl::size() {
    std::lock_guard<std::mutex> lk(m);
    return q.size();
}

void ChanImpl::close() {
    { std::lock_guard<std::mutex> lk(m); closed = true; }
    cv.notify_all();
    notifySelectWaiters();
}

// ---------------------------------------------------------------------------
// setup
// ---------------------------------------------------------------------------

// ---- sizeof / alignof static layout ---------------------------------------
// Kirn values are heap handles in the interpreter/VM, so a *static* byte size
// is only well defined for scalar primitives and for structs laid out C-style:
// fields in declaration order, each aligned to its natural alignment, the
// struct padded to its largest field alignment. Every non-scalar field
// (list/dict/set/str/optional/fn/ptr/ref) is a handle and counts as one
// machine word (8 bytes) with 8-byte alignment.
using StructTable = std::unordered_map<std::string, const Stmt*>;

static int alignUpBytes(int off, int a) { return a > 1 ? (off + a - 1) / a * a : off; }

static bool hasBitfieldAttr(const ast::Stmt& s) {
    for (const auto& d : s.decorators)
        if (d.bracket && d.name == "bitfield") return true;
    return false;
}

static int layoutAlignBytes(const ast::TypeP& t, const StructTable& structs,
                            int depth);

static int layoutSizeBytes(const ast::TypeP& t, const StructTable& structs,
                           int depth) {
    if (depth > 64) return 8;                 // recursive/opaque: treat as handle
    if (t && t->kind == ast::TyKind::Name) {
        int s = sema::typeSizeBytes(t->name);
        if (s >= 0) return s;
        auto it = structs.find(t->name);
        if (it != structs.end()) {
            if (hasBitfieldAttr(*it->second)) {
                int bits = 0;
                for (const auto& f : it->second->fields) {
                    int width = f.type && f.type->kind == ast::TyKind::Name
                                    ? sema::typeBitWidth(f.type->name) : -1;
                    bits += width >= 0 ? width : 8 * layoutSizeBytes(f.type, structs, depth + 1);
                }
                return (bits + 7) / 8;
            }
            int off = 0, maxA = 1;
            for (const auto& f : it->second->fields) {
                int fa = layoutAlignBytes(f.type, structs, depth + 1);
                off = alignUpBytes(off, fa);
                off += layoutSizeBytes(f.type, structs, depth + 1);
                if (fa > maxA) maxA = fa;
            }
            return alignUpBytes(off, maxA);
        }
    }
    return 8;                                 // handle / opaque
}

static int layoutAlignBytes(const ast::TypeP& t, const StructTable& structs,
                            int depth) {
    if (depth > 64) return 8;
    if (t && t->kind == ast::TyKind::Name) {
        int a = sema::typeAlignBytes(t->name);
        if (a >= 0) return a;
        auto it = structs.find(t->name);
        if (it != structs.end()) {
            if (hasBitfieldAttr(*it->second)) return 1;
            int maxA = 1;
            for (const auto& f : it->second->fields) {
                int fa = layoutAlignBytes(f.type, structs, depth + 1);
                if (fa > maxA) maxA = fa;
            }
            return maxA;
        }
    }
    return 8;
}

static int layoutFieldOffset(const std::string& typeName,
                             const std::string& fieldName,
                             const StructTable& structs) {
    auto it = structs.find(typeName);
    if (it == structs.end())
        panicHere("offset_of: unknown struct type '" + typeName + "'");
    if (hasBitfieldAttr(*it->second))
        panicHere("offset_of: bitfield structs have no byte field offsets");
    int off = 0;
    for (const auto& field : it->second->fields) {
        int fa = layoutAlignBytes(field.type, structs, 0);
        off = alignUpBytes(off, fa);
        if (field.name == fieldName) return off;
        off += layoutSizeBytes(field.type, structs, 0);
    }
    panicHere("offset_of: struct '" + typeName + "' has no field '" +
              fieldName + "'");
}

Interpreter::Interpreter(const Stmt& program) {
    globals_ = makeChild(nullptr);
    taskScheduler_ = std::make_unique<TaskScheduler>();
    unsigned hw = std::thread::hardware_concurrency();
    // Async methods are eager tasks and may await other async methods. Keep a
    // small reserve of workers for those nested continuations; with only one
    // worker per hardware thread, a chain of parent tasks waiting on children
    // can exhaust the pool even though every child is runnable.
    size_t workers = std::max<size_t>(2, std::min<size_t>(32, hw ? hw : 4));
    if (const char* configured = envGet("KIRN_NUM_THREADS")) {
        char* end = nullptr;
        long requested = std::strtol(configured, &end, 10);
        if (end != configured && *end == '\0' && requested >= 2 && requested <= 4096)
            workers = static_cast<size_t>(requested);
    }
    taskScheduler_->start(workers);
    installBuiltins();
    program_ = &program;
}

Interpreter::~Interpreter() {
    dumpVmProfile();
#ifndef _WIN32
    for (const auto& [fn, entry] : vmNativeJit_)
        if (entry && entry->handle) dlclose(entry->handle);
    vmNativeJit_.clear();
#endif
    shutdownThreads();
    {
        std::lock_guard<std::recursive_mutex> lock(callbackM_);
        for (void* callback : callbacks_) ffi::unregisterCallback(callback);
        callbacks_.clear();
    }
    collectGc();
    // Function and builtin values may close over the global environment.  The
    // environment in turn owns those values, so ordinary shared_ptr teardown
    // cannot break this intentional runtime cycle.  Release interpreter-owned
    // roots explicitly before globals_ itself is destroyed; this also keeps
    // sanitizer runs from reporting every builtin's captured argument names as
    // leaked allocations.
    methodDecorators_.clear();
    structEnv_.clear();
    impls_.clear();
    for (auto& entry : loadedModules_) {
        if (entry.second) {
            entry.second->vars.clear();
            entry.second->parent.reset();
        }
    }
    loadedModules_.clear();
    ffiHandles_.clear();
    moduleAstCache_.clear();
    bucket_.clear();
    {
        std::lock_guard<std::mutex> lock(defersM_);
        defers_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(usingsM_);
        usings_.clear();
    }
    if (globals_) {
        globals_->vars.clear();
        globals_->parent.reset();
    }
    releaseValueContainerCycles();
}

size_t Interpreter::collectGc() {
    if (!gcEnabled_) return 0;
    std::lock_guard<std::mutex> lock(gcM_);
    return collectHeapCycles();
}

Value Interpreter::run(bool testMode) {
    // deferred so hosts can configure module search paths between
    // construction and execution (imports run during collection)
    if (!collected_) {
        collected_ = true;
        collectProgram(*program_);
    }
    auto runTests = [this]() -> size_t {
        std::vector<const Stmt*> tests;
        for (const auto& entry : funcs_) {
            const Stmt* fn = entry.second;
            for (const auto& d : fn->decorators) {
                if (d.name == "test") {
                    tests.push_back(fn);
                    break;
                }
            }
        }
        std::sort(tests.begin(), tests.end(),
                  [](const Stmt* a, const Stmt* b) {
                      if (a->span.line != b->span.line)
                          return a->span.line < b->span.line;
                      return a->span.col < b->span.col;
                  });
        for (const Stmt* test : tests) {
            CallFrameGuard guard(test->name, test->span.line, test->span.col);
            runFunc(test, {}, {}, globals_);
        }
        return tests.size();
    };
    const Stmt* entry = nullptr;
    auto it = funcs_.find("main");
    if (it != funcs_.end()) {
        entry = it->second;
    } else {
        for (const auto& sp : program_->body) {
            const Stmt& candidate = *sp;
            if (candidate.kind != ast::StKind::FuncDef) continue;
            for (const auto& d : candidate.decorators) {
                if (!d.bracket || d.name != "main") continue;
                if (entry)
                    panicHere("multiple functions marked @[main]");
                entry = &candidate;
                break;
            }
        }
    }
    if (!entry) {
        // A test-only module may omit main and expose one or more
        // `@[test] fn` declarations.  Run each test in source/collection
        // order; async test bodies use the same task-aware interpreter path
        // as an async main.  Ordinary run targets still retain the clear
        // no-main diagnostic when they contain no test declarations.
        if (runTests() == 0) panicHere("no main() defined");
        shutdownThreads();
        return Value::none();
    }
    CallFrameGuard mainGuard(entry->name, entry->span.line,
                             entry->span.col);
    Value r = runFunc(entry, {}, {}, globals_);
    if (testMode) runTests();
    shutdownThreads();
    return r;
}

// True for the native/prebound pseudo-modules. A bare `import m;` for one of
// these must never be satisfied by a same-named *.kn file: a stdlib module such
// as pat/parallel.kn starts with `import parallel;` (the native module), and if
// the entry file lives in that same directory the file resolver finds
// parallel.kn and binds the module to *itself* - `parallel.current_num_threads()`
// then recurses until the stack overflows.
static bool isPreboundModule(const std::string& name) {
    for (const char* m :
         {"math", "time", "io", "mem", "json", "text", "os", "parallel",
          "error", "sync", "reflect", "net", "bytes", "sys", "process", "socket", "crypto", "compress", "sqlite", "console", "keyboard"})
        if (name == m) return true;
    return false;
}

void Interpreter::registerDerivedSerdeTraits(const Stmt& s, Env env) {
    if (s.kind != ast::StKind::StructDef && s.kind != ast::StKind::EnumDef)
        return;
    for (const auto& trait : {std::string("Serialize"),
                              std::string("Deserialize"),
                              std::string("Debug"), std::string("Repr"),
                              std::string("Eq"),
                              std::string("Hash"), std::string("Clone"),
                              std::string("Ord"), std::string("Default")}) {
        const bool record = decoratorIsRecord(s);
        const bool recordTrait = record &&
            (trait == "Debug" || trait == "Eq" || trait == "Clone");
        if (!decoratorDerives(s, trait) && !recordTrait) continue;
        ImplEntry ent;
        ent.traitName = trait;
        ent.typeName = s.name;
        ent.env = env;
        impls_.push_back(std::move(ent));
    }
}

void Interpreter::collectProgram(const Stmt& program) {
    // Foreign sidecars may refer to packed structs declared in the importing
    // module. Register those declarations before the parallel FFI preload so
    // layout descriptors are available during shim construction.
    for (const auto& sp : program.body) {
        if (sp->kind == ast::StKind::StructDef) {
            structs_[sp->name] = sp.get();
            structEnv_[sp->name] = globals_;
        }
    }
    // Independent top-level foreign imports can compile in parallel. The
    // loader protects its shared module maps; the expensive compiler/cache
    // work remains outside that lock, so C/C++/Rust/Go modules do not serialize
    // merely because Kirn discovers them in source order.
    std::vector<std::pair<std::string, std::string>> foreignRequests;
    std::set<std::string> scheduledForeign;
    for (const auto& sp : program.body) {
        const Stmt& import = *sp;
        if (import.kind != ast::StKind::Import || !import.foreignImport || import.foreignEmbed)
            continue;
        // Embedded interpreters own thread/GIL lifecycle state. Keep Python
        // and Ruby on Kirn's execution thread; compiled foreign toolchains can
        // safely build independently in workers.
        if (import.foreignLang != "c" && import.foreignLang != "cpp" &&
            import.foreignLang != "rust" && import.foreignLang != "go")
            continue;
        const std::string key = import.foreignLang + ":" + import.moduleName;
        if (!scheduledForeign.insert(key).second) continue;
        const std::string language = import.foreignLang;
        const std::string module = import.moduleName;
        foreignRequests.emplace_back(language, module);
    }
    size_t workerCount = std::thread::hardware_concurrency();
    if (workerCount == 0) workerCount = 1;
    if (const char* configured = std::getenv("KIRN_FFI_JOBS"); configured && *configured) {
        try {
            const size_t requested = std::stoull(configured);
            if (requested == 0) {
                panicHere("KIRN-FFI-E0710: KIRN_FFI_JOBS must be a positive integer");
            }
            workerCount = requested;
        } catch (...) {
            panicHere("KIRN-FFI-E0710: KIRN_FFI_JOBS must be a positive integer");
        }
    }
    workerCount = std::min(workerCount, std::max<size_t>(1, foreignRequests.size()));
    for (size_t first = 0; first < foreignRequests.size(); first += workerCount) {
        std::vector<std::future<void>> batch;
        const size_t last = std::min(first + workerCount, foreignRequests.size());
        batch.reserve(last - first);
        for (size_t i = first; i < last; ++i) {
            const auto [language, module] = foreignRequests[i];
            batch.push_back(std::async(std::launch::async, [this, language, module] {
                loadForeignModule(language, module);
            }));
        }
        for (auto& load : batch) load.get();
    }

    for (const auto& sp : program.body) {
        const Stmt& s = *sp;
        switch (s.kind) {
            case ast::StKind::FuncDef:
                if (s.externDef && !s.externLibrary.empty()) {
                    std::string key = s.externLibrary;
                    if (key.find(':') == std::string::npos) key = "c:" + key;
                    std::lock_guard<std::mutex> lock(ffiLoadM_);
                    auto mod = ffiModules_.find(key);
                    if (mod == ffiModules_.end())
                        panicHere("KIRN-FFI-E0007: extern function '" + s.name +
                                  "' requires an explicitly imported library '" + key + "'");
                    std::string symbol = s.externSymbol.empty() ? s.name : s.externSymbol;
                    auto fit = mod->second->functions.find(symbol);
                    if (fit == mod->second->functions.end())
                        panicHere("KIRN-FFI-E0007: symbol '" + symbol +
                                  "' was not found in '" + key + "'");
                    ffi::FfiFuncShim shim = fit->second;
                    shim.name = s.name;
                    shim.signature = ffi::signatureFor(s);
                    // Preserve the loader's ABI kinds and packed-layout
                    // descriptors when an importing declaration aliases a
                    // sidecar symbol; rebuilding from the alias alone would
                    // erase the aggregate's layout metadata.
                    if (fit->second.signature.args.size() == shim.signature.args.size()) {
                        shim.signature.args = fit->second.signature.args;
                        shim.signature.packedArgs = fit->second.signature.packedArgs;
                    }
                    globals_->vars[s.name] = Value{};
                    globals_->vars[s.name].k = VK::Builtin;
                    globals_->vars[s.name].bi = [shim](std::vector<Value>& args) {
                        return shim.invokeScalar(args);
                    };
                } else if (!s.externDef) {
                    funcs_[s.name] = &s;
                    // A user function shadows a prelude builtin of the same
                    // name (checker already allows the override).
                    globals_->vars.erase(s.name);
                }
                break;
            case ast::StKind::StructDef:
                structs_[s.name] = &s;
                structEnv_[s.name] = globals_;
                registerDerivedSerdeTraits(s, globals_);
                break;
            case ast::StKind::EnumDef:
                enums_[s.name] = &s;
                registerEnumDerive(s);
                registerDerivedSerdeTraits(s, globals_);
                break;
            case ast::StKind::TraitDef:  traits_[s.name] = &s;  break;
            case ast::StKind::ImplDef: {
                ImplEntry ent;
                ent.traitName = s.implTrait ? s.implTrait->name : "";
                ent.typeName  = s.implType ? s.implType->name : "";
                ent.env = globals_;
                for (const auto& m : s.body)
                    if (m->kind == ast::StKind::FuncDef)
                        ent.methods[m->name] = m.get();
                impls_.push_back(std::move(ent));
                break;
            }
            case ast::StKind::ConstDecl:
            case ast::StKind::VarDecl: {
                Value v = s.value ? eval(*s.value, globals_) : Value::none();
                if (s.declType && s.declType->kind == ast::TyKind::Name)
                    v.declTyName = s.declType->name;
                globals_->vars[s.target->text] = std::move(v);
                break;
            }
            case ast::StKind::Import: {
                if (s.foreignImport) {
                    std::string module = s.moduleName;
                    if (s.foreignEmbed) {
                        if (s.foreignLang == "go") {
                            // Go's c-shared artifact carries a process-wide
                            // runtime. Refuse a second distinct embedded guest
                            // instead of risking two runtimes in one process.
                            if (!goEmbeddedSource_.empty() && goEmbeddedSource_ != s.foreignSource)
                                panicHere("KIRN-FFI-E0410: only one distinct embedded Go guest is allowed per process");
                            goEmbeddedSource_ = s.foreignSource;
                        }
                        auto hash = std::hash<std::string>{}(s.foreignLang + "\n" + s.foreignSource);
                        // Go ignores source files whose basename starts with '_' or '.'.
                        module = "kirn_embed_" + std::to_string(hash);
                        fs::path dir = fs::temp_directory_path() / "kirn-ffi" / "embedded";
                        std::error_code ec;
                        fs::create_directories(dir, ec);
                        fs::path path = dir / (module + (s.foreignLang == "cpp" ? ".cpp" :
                                                         s.foreignLang == "rust" ? ".rs" :
                                                         s.foreignLang == "go" ? ".go" :
                                                         s.foreignLang == "python" ? ".py" :
                                                         s.foreignLang == "ruby" ? ".rb" : ".c"));
                        if (!fs::is_regular_file(path)) {
                            std::ofstream out(path, std::ios::binary | std::ios::trunc);
                            out << s.foreignSource;
                        }
                        ffiEmbeddedPaths_[s.foreignLang + ":" + module] = path.string();
                    }
                    Value dep = loadForeignModule(s.foreignLang, module);
                    if (s.foreignEmbed) {
                        auto fit = ffiModules_.find(s.foreignLang + ":" + module);
                        if (fit != ffiModules_.end()) {
                            for (const auto& [name, shim] : fit->second->functions) {
                                Value fn;
                                fn.k = VK::Builtin;
                                fn.bi = [shim](std::vector<Value>& args) { return shim.invokeScalar(args); };
                                globals_->vars[name] = std::move(fn);
                            }
                        }
                    }
                    if (!s.fromImport) {
                        std::string bind = s.importAlias.empty() ? module : s.importAlias;
                        size_t cut = bind.find_last_of("/.");
                        if (cut != std::string::npos) bind.erase(0, cut + 1);
                        globals_->vars[bind] = dep;
                    } else {
                        for (const auto& item : s.importItems) {
                            const std::string& bind = item.alias.empty() ? item.name : item.alias;
                            globals_->vars[bind] = moduleMember(dep.typeName, item.name);
                        }
                    }
                    break;
                }
                if (!s.fromImport) {
                    // real module file (project package or stdlib) first, but a
                    // bare prebound-module name always binds the native module
                    // (see isPreboundModule).
                    Value real = isPreboundModule(s.moduleName)
                                     ? Value::none()
                                     : loadModuleFile(s.moduleName);
                    if (real.k != VK::None) {
                        // unaliased imports bind the last path segment
                        // ("util.kn" -> util, "a/b.kn" -> b)
                        std::string bind = s.importAlias;
                        if (bind.empty()) {
                            std::string mn = s.moduleName;
                            if (mn.size() > 3 &&
                                mn.compare(mn.size() - 3, 3, ".kn") == 0)
                                mn.erase(mn.size() - 3);
                            size_t cut = mn.find_last_of("/.");
                            bind = cut == std::string::npos
                                       ? mn
                                       : mn.substr(cut + 1);
                        }
                        globals_->vars[bind] = real;
                    } else {
                        auto parts = splitDots(s.moduleName);
                        globals_->vars[s.importAlias.empty() ? parts[0]
                                                             : s.importAlias] =
                            Value::module(parts[0]);
                    }
                } else {
                    Value mod = resolveModulePath(s.moduleName);
                    for (const auto& item : s.importItems) {
                        const std::string& bind =
                            item.alias.empty() ? item.name : item.alias;
                        globals_->vars[bind] =
                            moduleMember(mod.typeName, item.name);
                    }
                }
                break;
            }
            case ast::StKind::TempDecl:
            case ast::StKind::BucketDecl:
            case ast::StKind::LocalDecl:
            case ast::StKind::GlobalDecl:
            case ast::StKind::Del:
            case ast::StKind::Yield:
                if (s.kind == ast::StKind::Yield)
                    panicHere("'yield' outside of a generator function");
                else
                    exec(s, globals_);
                break;
            default: break;
        }
    }
    // POWER_PLAN §1: apply Tier-2 (`@name`) decorators to top-level function
    // declarations once every function is collected. A decorator is an ordinary
    // callable; `@a @b fn f` applies bottom-up (b(f), then a(b(f))), as in
    // Python. The final value is bound in globals so it shadows the raw `funcs_`
    // entry on name lookup.
    for (const auto& sp : program.body) {
        const Stmt& s = *sp;
        if (s.kind != ast::StKind::FuncDef || s.externDef) continue;
        bool bare = false;
        for (const auto& d : s.decorators)
            if (!compilerBareDecorator(d)) { bare = true; break; }
        if (!bare) continue;
        Value fn;
        fn.k = VK::Fn;
        fn.fn = &s;
        fn.env = globals_;
        for (auto it = s.decorators.rbegin(); it != s.decorators.rend(); ++it) {
            if (it->bracket || compilerBareDecorator(*it)) continue;
            ast::Expr id;
            id.kind = ast::ExKind::Ident;
            id.text = it->name;
            id.span = it->span;
            Value dec = eval(id, globals_);
            // Python semantics: @deco(args...) is deco(args...)(f); @deco is deco(f)
            if (!it->args.empty()) {
                std::vector<Value> dargs;
                for (const auto& a : it->args)
                    dargs.push_back(eval(*a.value, globals_));
                dec = callValue(std::move(dec), std::move(dargs), it->span.line,
                                it->span.col);
            }
            std::vector<Value> argv;
            argv.push_back(std::move(fn));
            fn = callValue(std::move(dec), std::move(argv), it->span.line,
                           it->span.col);
        }
        globals_->vars[s.name] = std::move(fn);
    }
    mergeInheritance();

    // Methods use the same Python-style bottom-up decorator semantics as
    // top-level functions.  Cache the resulting callable by declaration so a
    // recursive method call does not stack the wrapper repeatedly.
    auto decorateMethod = [this](const Stmt* method, Env menv) {
        if (!method || method->kind != ast::StKind::FuncDef || method->externDef)
            return;
        bool bare = false;
        for (const auto& d : method->decorators)
            if (!compilerBareDecorator(d)) { bare = true; break; }
        if (!bare) return;
        Value fn;
        fn.k = VK::Fn;
        fn.fn = method;
        fn.env = menv ? menv : globals_;
        for (auto it = method->decorators.rbegin();
             it != method->decorators.rend(); ++it) {
            if (it->bracket || compilerBareDecorator(*it)) continue;
            ast::Expr id;
            id.kind = ast::ExKind::Ident;
            id.text = it->name;
            id.span = it->span;
            Value dec = eval(id, globals_);
            if (!it->args.empty()) {
                std::vector<Value> dargs;
                for (const auto& a : it->args)
                    dargs.push_back(eval(*a.value, globals_));
                dec = callValue(std::move(dec), std::move(dargs),
                                it->span.line, it->span.col);
            }
            fn = callValue(std::move(dec), {std::move(fn)}, it->span.line,
                           it->span.col);
        }
        methodDecorators_[method] = std::move(fn);
    };
    for (const auto& entry : structs_) {
        Env menv = globals_;
        auto ei = structEnv_.find(entry.first);
        if (ei != structEnv_.end() && ei->second) menv = ei->second;
        for (const auto& m : entry.second->body)
            decorateMethod(m.get(), menv);
    }
    for (const auto& impl : impls_)
        for (const auto& method : impl.methods)
            decorateMethod(method.second, impl.env);
}

// Materialize single-inheritance: for every StructDef whose `baseName` is set,
// replace its stored node with one carrying the base's fields + methods merged
// in (derived methods override base methods of the same name; derived fields
// override base fields of the same name). Runs after structs_ is populated.
void Interpreter::mergeInheritance() {
    inheritedStructNodes_.clear();

    for (const auto& child : structs_) {
        const Stmt& s = *child.second;
        if (s.baseName.empty()) continue;
        // Resolve the nearest fully-merged *base* by following the chain.
        std::function<const Stmt*(const std::string&)> ancestor =
            [&](const std::string& name) -> const Stmt* {
            auto sit = structs_.find(name);
            if (sit == structs_.end()) return &s;       // base missing: keep as-is
            const Stmt& sd = *sit->second;
            if (sd.baseName.empty()) return &sd;        // fully-resolved base
            return ancestor(sd.baseName);               // resolve ancestor first
        };
        const Stmt* base = ancestor(s.baseName);
        if (!base || base == &s) continue;              // cycle/self: avoid infinite

        auto merged = cloneStmt(&s);                    // start from derived node
        // Fields: base fields first (skipping any overridden by derived), then
        // derived fields (derived name wins for shadowing).
        std::vector<ast::FieldDecl> workFields;
        for (const auto& bf : base->fields) {
            bool overridden = false;
            for (const auto& df : s.fields)
                if (df.name == bf.name) { overridden = true; break; }
            if (!overridden) workFields.push_back(cloneField(bf));
        }
        for (const auto& df : s.fields) workFields.push_back(cloneField(df));
        merged->fields = std::move(workFields);
        // Methods: base methods (excluding names overridden by derived), then
        // derived methods (derived/o virtual dispatch wins).
        std::vector<std::string> derivedNames;
        for (const auto& dm : s.body)
            if (dm->kind == ast::StKind::FuncDef) derivedNames.push_back(dm->name);
        std::vector<ast::StmtP> workBody;
        for (const auto& bm : base->body) {
            if (bm->kind != ast::StKind::FuncDef) continue;
            bool overridden = false;
            for (const auto& dn : derivedNames)
                if (dn == bm->name) { overridden = true; break; }
            if (!overridden) workBody.push_back(cloneStmt(bm.get()));
        }
        for (const auto& dm : s.body) workBody.push_back(cloneStmt(dm.get()));
        merged->body = std::move(workBody);
        merged->baseName.clear();                       // now effective
        inheritedStructNodes_.push_back(std::move(merged));
        structs_[child.first] = inheritedStructNodes_.back().get();
    }
}

// ---------------------------------------------------------------------------
// builtins & pseudo-modules
// ---------------------------------------------------------------------------

static Value biFn(std::vector<std::string> params, BuiltinFn fn) {
    Value v;
    v.k = VK::Builtin;
    v.biParams = std::move(params);
    v.bi = std::move(fn);
    return v;
}

// ---- M9: `sync` primitives -------------------------------------------------
// One impl allocation per Mutex/RwMutex/WaitGroup/Once/Cond/Atomic value; the
// VK tag selects which fields and surface are live. Mutex is a plain std::mutex
// so `Cond.wait` can adopt it; RwMutex tracks readers/writer explicitly; Atomic
// maps to std::atomic with sequential consistency.
struct SyncImpl {
    std::mutex m;
    std::condition_variable cv;
    // Mutex
    std::thread::id owner;
    bool locked = false;
    // Once
    bool done = false;
    bool onceRunning = false;
    // WaitGroup
    int64_t count = 0;
    // RwMutex (readers may share; a writer is exclusive)
    int readers = 0;
    bool writer = false;
    // Atomic
    int elem = 0;                              // 0 = int, 1 = bool, 2 = float
    std::atomic<int64_t> ai{0};
    std::atomic<bool> ab{false};
    std::atomic<double> ad{0.0};
    int barrierParties = 0;
    int barrierArrived = 0;
    int barrierGeneration = 0;
    int semaphorePermits = 0;
};

static Value makeSync(VK kind) {
    Value v;
    v.k = kind;
    v.sync = std::make_shared<SyncImpl>();
    return v;
}

static Value syncCtorMutex() {
    return biFn({}, [](std::vector<Value>&) { return makeSync(VK::Mutex); });
}
static Value syncCtorRwMutex() {
    return biFn({}, [](std::vector<Value>&) { return makeSync(VK::RwMutex); });
}
static Value syncCtorWaitGroup() {
    return biFn({}, [](std::vector<Value>&) { return makeSync(VK::WaitGroup); });
}
static Value syncCtorOnce() {
    return biFn({}, [](std::vector<Value>&) -> Value {
        return makeSync(VK::Once);
    });
}
static Value syncCtorCond() {
    return biFn({}, [](std::vector<Value>&) -> Value {
        return makeSync(VK::Cond);
    });
}
static Value syncCtorAtomic() {
    return biFn({"init"}, [](std::vector<Value>& a) -> Value {
        Value v = makeSync(VK::Atomic);
        if (!a.empty() && a[0].k != VK::None) {
            const Value& init = a[0];
            if (init.k == VK::Bool) {
                v.sync->elem = 1;
                v.sync->ab.store(init.b);
            } else if (init.k == VK::Float) {
                v.sync->elem = 2;
                v.sync->ad.store(init.d);
            } else if (init.k == VK::Int) {
                v.sync->elem = 0;
                v.sync->ai.store(init.i);
            } else {
                panicHere("Atomic requires an Int, Bool, or Float initial value");
            }
        }
        return v;
    });
}
static Value syncCtorBarrier(std::vector<Value>& a) {
    if (a.empty() || a[0].k != VK::Int || a[0].i < 1) panicHere("Barrier requires positive parties");
    Value v = makeSync(VK::Barrier); v.sync->barrierParties = (int)a[0].i; return v;
}
static Value syncCtorSemaphore(std::vector<Value>& a) {
    if (a.empty() || a[0].k != VK::Int || a[0].i < 0) panicHere("Semaphore requires non-negative permits");
    Value v = makeSync(VK::Semaphore); v.sync->semaphorePermits = (int)a[0].i; return v;
}

// ---- M8: heap helpers (a heap is just a list kept in heap order) ----------
static bool heapLt(const Value& x, const Value& y, bool max) {
    return max ? valLess(y, x) : valLess(x, y);
}
static void heapSiftUp(std::vector<Value>& h, size_t i, bool max) {
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (!heapLt(h[i], h[p], max)) break;
        std::swap(h[i], h[p]);
        i = p;
    }
}
static void heapSiftDown(std::vector<Value>& h, size_t i, bool max) {
    size_t n = h.size();
    for (;;) {
        size_t l = 2 * i + 1, r = 2 * i + 2, best = i;
        if (l < n && heapLt(h[l], h[best], max)) best = l;
        if (r < n && heapLt(h[r], h[best], max)) best = r;
        if (best == i) break;
        std::swap(h[i], h[best]);
        i = best;
    }
}

void Interpreter::installBuiltins() {
    globals_->vars["print"] = biFn({}, [](std::vector<Value>& a) -> Value {
        std::string out;
        for (size_t i = 0; i < a.size(); ++i) {
            if (i) out += ' ';
            out += toStr(a[i]);
        }
        std::cout << out << '\n';
        return Value::none();
    });

    // Phase 16: register the currently supported C callback ABI. The callback
    // receives two i64 values and returns i64/bool; the registry owns the
    // trampoline until this interpreter is destroyed.
    globals_->vars["callback"] = biFn({"fn"}, [this](std::vector<Value>& a) -> Value {
        if (a.size() != 1 || a[0].k != VK::Fn)
            panicHere("callback() expects a function value");
        if (!a[0].fn) {
            panicHere("KIRN-FFI-E0411: callback target must be a named function declared @[cb]");
        }
        bool callbackDecl = false;
        for (const auto& d : a[0].fn->decorators) {
            if (d.bracket && d.name == "cb") {
                callbackDecl = true;
                break;
            }
        }
        if (!callbackDecl) {
            panicHere("KIRN-FFI-E0411: callback target '" + a[0].fn->name +
                      "' must be declared @[cb]");
        }
        Value target = a[0];
        std::string error;
        void* address = ffi::registerCallback(
            [this, target](int64_t x, int64_t y) mutable -> Value {
                std::lock_guard<std::recursive_mutex> lock(callbackM_);
                return callValue(target, {Value::integer(x), Value::integer(y)}, 0, 0);
            }, error);
        if (!address) panicHere(error);
        {
            std::lock_guard<std::recursive_mutex> lock(callbackM_);
            callbacks_.push_back(address);
        }
        return Value::ffiPointer(address);
    });

    // In-process benchmark primitive used by `kirn bench` fixtures. Keeping
    // the loop inside one interpreter removes process-start and module-load
    // noise from the reported FFI call measurement.
    globals_->vars["bench"] = biFn({"fn", "iterations"}, [this](std::vector<Value>& a) -> Value {
        if (a.size() != 2 || (a[0].k != VK::Fn && a[0].k != VK::Builtin) ||
            a[1].k != VK::Int || a[1].i <= 0)
            panicHere("bench() expects a callable and a positive iteration count");
        const int64_t iterations = a[1].i;
        Value last = Value::none();
        auto start = std::chrono::steady_clock::now();
        for (int64_t i = 0; i < iterations; ++i)
            last = callValue(a[0], {}, 0, 0);
        auto end = std::chrono::steady_clock::now();
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
        Value result = Value::dict();
        result.map->emplace_back(Value::str("iterations"), Value::integer(iterations));
        result.map->emplace_back(Value::str("elapsed_ns"), Value::integer(nanos));
        result.map->emplace_back(Value::str("per_call_ns"),
                                  Value::floating(static_cast<double>(nanos) / iterations));
        result.map->emplace_back(Value::str("last"), std::move(last));
        return result;
    });
    globals_->vars["bench_call"] = biFn({"fn", "args", "iterations"}, [this](std::vector<Value>& a) -> Value {
        if (a.size() != 3 || (a[0].k != VK::Fn && a[0].k != VK::Builtin) ||
            (a[1].k != VK::List && a[1].k != VK::Tuple) || !a[1].vec ||
            a[2].k != VK::Int || a[2].i <= 0)
            panicHere("bench_call() expects a callable, argument list, and positive iteration count");
        const int64_t iterations = a[2].i;
        const std::vector<Value> callArgs = *a[1].vec;
        Value last = Value::none();
        auto start = std::chrono::steady_clock::now();
        if (a[0].k == VK::Builtin) {
            // Builtin/FFI shims consume their vector by reference. Reusing it
            // avoids one allocator round-trip per scalar benchmark call while
            // preserving the existing copy-back path for array arguments.
            std::vector<Value> args = callArgs;
            if (a[0].ffiShim) {
                auto* shim = static_cast<const ffi::FfiFuncShim*>(a[0].ffiShim);
                if (shim->batch) {
                    last = shim->batch(args, iterations);
                } else if (shim->scalarEligible()) {
                    std::array<int64_t, 6> rawArgs{};
                    for (size_t i = 0; i < args.size(); ++i) {
                        if (args[i].k == VK::Int) rawArgs[i] = args[i].i;
                        else if (args[i].k == VK::Bool) rawArgs[i] = args[i].b ? 1 : 0;
                        else if (args[i].k == VK::Char) rawArgs[i] = static_cast<int64_t>(args[i].ch);
                        else panicHere("bench_call() scalar fast path expects integer-like arguments");
                    }
                    const int64_t raw = shim->invokeScalarRawBatch(
                        rawArgs.data(), args.size(), iterations);
                    if (shim->signature.ret == ffi::Kind::Void)
                        last = Value::none();
                    else if (shim->signature.ret == ffi::Kind::Bool)
                        last = Value::boolean(raw != 0);
                    else if (shim->signature.ret == ffi::Kind::Char)
                        last = Value::chr(static_cast<char32_t>(raw));
                    else
                        last = Value::integer(raw);
                } else {
                    for (int64_t i = 0; i < iterations; ++i)
                        last = shim->invokeScalar(args);
                }
            } else {
                for (int64_t i = 0; i < iterations; ++i)
                    last = a[0].bi(args);
            }
        } else {
            for (int64_t i = 0; i < iterations; ++i) {
                std::vector<Value> args = callArgs;
                last = callValue(a[0], std::move(args), 0, 0);
            }
        }
        auto end = std::chrono::steady_clock::now();
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
        Value result = Value::dict();
        result.map->emplace_back(Value::str("iterations"), Value::integer(iterations));
        result.map->emplace_back(Value::str("elapsed_ns"), Value::integer(nanos));
        result.map->emplace_back(Value::str("per_call_ns"),
                                  Value::floating(static_cast<double>(nanos) / iterations));
        result.map->emplace_back(Value::str("last"), std::move(last));
        return result;
    });

    // keyword/named constants used as plain identifiers
    globals_->vars["nil"] = Value::none();
    globals_->vars["NaN"] = Value::floating(NAN);
    globals_->vars["inf"] = Value::floating(INFINITY);

    globals_->vars["len"] = biFn({"x"}, [this](std::vector<Value>& a) -> Value {
        const Value& v = a[0];
        if ((v.k == VK::Struct || v.k == VK::Heap) && hasStructMethod(v, "len"))
            return invokeMethod(v, "len", {}, {}, globals_, 0, 0, nullptr);
        switch (v.k) {
            case VK::Str:
            case VK::Bytes:
                return Value::integer((int64_t)v.s.size());
            case VK::ByteArray:
                return Value::integer((int64_t)(v.bstr ? v.bstr->size() : 0));
            case VK::View:
                return Value::integer((int64_t)v.vlen);
            case VK::List:
            case VK::Tuple:
            case VK::Set:
            case VK::Deque:
                return Value::integer((int64_t)v.vec->size());
            case VK::Counter: {
                int64_t n = 0;
                for (auto& kv : *v.map)
                    if (kv.second.k == VK::Int && kv.second.i != 0) ++n;
                return Value::integer(n);
            }
            case VK::Dict:
                return Value::integer((int64_t)v.map->size());
            case VK::Range: {
                int64_t hi = v.inclusive ? v.hi + 1 : v.hi;
                if (v.step <= 0) panicHere("range step must be positive");
                return Value::integer(hi > v.lo ? (hi - v.lo + v.step - 1) / v.step : 0);
            }
            default: panicHere("len() unsupported operand");
        }
    });

    globals_->vars["__Sqrt"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
        return Value::floating(std::sqrt(d));
    });
    globals_->vars["Rational"] = biFn({"num", "den"}, [](std::vector<Value>& a) -> Value {
        int64_t n = a[0].i;
        int64_t d = a[1].i;
        if (d == 0) panicHere("rational denominator cannot be zero");
        // normalize by gcd (Euclidean algorithm)
        int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
        while (y) { int64_t t = y; y = x % y; x = t; }
        int64_t g = x;
        n /= g;
        d /= g;
        if (d < 0) { n = -n; d = -d; }
        Value v;
        v.k = VK::Rational;
        v.num = n;
        v.den = d;
        return v;
    });
    globals_->vars["Numerator"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Rational) panicHere("numerator: argument is not a rational");
        return Value::integer(a[0].num);
    });
    globals_->vars["Denominator"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Rational) panicHere("denominator: argument is not a rational");
        return Value::integer(a[0].den);
    });
    globals_->vars["ToFloat"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Rational) panicHere("to_float: argument is not a rational");
        return Value::floating((double)a[0].num / (double)a[0].den);
    });
globals_->vars["ToInt"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Rational) panicHere("to_int: argument is not a rational");
        // truncation toward zero
        return Value::integer((a[0].num >= 0 ? a[0].num : -a[0].num) / a[0].den * (a[0].num >= 0 ? 1 : -1));
    });
    globals_->vars["ToRational"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        const Value& v = a[0];
        if (v.k == VK::Int) {
            Value r; r.k = VK::Rational; r.num = v.i; r.den = 1; return r;
        }
        if (v.k == VK::Rational) return v;
        if (v.k == VK::BigInt) {
            if (!v.limbs || v.limbs->empty()) {
                Value r; r.k = VK::Rational; r.num = 0; r.den = 1; return r;
            }
            for (size_t i = 1; i < v.limbs->size(); ++i)
                if ((*v.limbs)[i] != 0) panicHere("to_rational: numerator out of range");
            if ((*v.limbs)[0] > (uint64_t)INT64_MAX)
                panicHere("to_rational: numerator out of range");
            Value r; r.k = VK::Rational;
            r.num = (int64_t)(*v.limbs)[0];
            r.den = 1;
            if (v.neg) r.num = -r.num;
            return r;
        }
        panicHere("to_rational: unsupported operand");
        return Value::none();
    });
    globals_->vars["Complex"] = biFn({"re", "im"}, [](std::vector<Value>& a) -> Value {
        auto d = [](const Value& v) -> double {
            if (v.k == VK::Float) return v.d;
            if (v.k == VK::Int) return (double)v.i;
            if (v.k == VK::Rational) return (double)v.num / (double)v.den;
            if (v.k == VK::Complex) return v.re;
            panicHere("complex: bad component");
            return 0.0;
        };
        double re = d(a[0]);
        double im = a.size() > 1 ? d(a[1]) : 0.0;
        return Value::complexNum(re, im);
    });
    globals_->vars["__Complex"] = globals_->vars["Complex"];
    globals_->vars["Decimal"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Str) return decParse(a[0].s);
        if (a[0].k == VK::Int) return decFromSigned(std::to_string(a[0].i), 0);
        if (a[0].k == VK::Float) return decFromDouble(a[0].d);
        if (a[0].k == VK::Decimal) return a[0];
        if (a[0].k == VK::Rational)
            return decDiv(decFromSigned(std::to_string(a[0].num), 0),
                          decFromSigned(std::to_string(a[0].den), 0));
        panicHere("decimal: unsupported argument");
        return Value::none();
    });
    globals_->vars["__Decimal"] = globals_->vars["Decimal"];
    auto makeBigFloat = [](std::vector<Value>& a) -> Value {
        uint32_t prec = 128;
        if (a.size() > 1) {
            if (a[1].k != VK::Int || a[1].i < 2 || a[1].i > 65536)
                panicHere("big_float: precision must be an integer in [2, 65536]");
            prec = static_cast<uint32_t>(a[1].i);
        }
        if (a[0].k == VK::BigFloat) {
            if (a.size() == 1) return a[0];
            prec = static_cast<uint32_t>(a[1].i);
        }
        return bfFromText(numericText(a[0]), prec);
    };
    globals_->vars["BigFloat"] = biFn({"x", "prec"}, makeBigFloat);
    globals_->vars["big_float"] = globals_->vars["BigFloat"];
    globals_->vars["ComplexReal"] = biFn({"z"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Complex) panicHere("complex_real: argument is not a complex");
        return Value::floating(a[0].re);
    });
    globals_->vars["ComplexImag"] = biFn({"z"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Complex) panicHere("complex_imag: argument is not a complex");
        return Value::floating(a[0].im);
    });
    globals_->vars["ComplexConj"] = biFn({"z"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Complex) panicHere("complex_conj: argument is not a complex");
        return Value::complexNum(a[0].re, -a[0].im);
    });
    globals_->vars["ComplexAbs"] = biFn({"z"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Complex) panicHere("complex_abs: argument is not a complex");
        return Value::floating(std::hypot(a[0].re, a[0].im));
    });
    globals_->vars["FAbs"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("fabs: argument is not a float");
        return Value::floating(std::fabs(a[0].d));
    });
    globals_->vars["__Abs"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Int)
            return Value::integer(a[0].i < 0 ? -a[0].i : a[0].i);
        if (a[0].k == VK::Float) return Value::floating(std::fabs(a[0].d));
        panicHere("abs: argument is not a number");
        return Value::none();
    });
    globals_->vars["Floor"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("floor: argument is not a float");
        return Value::integer(checkedFloatToInt(std::floor(a[0].d), "floor"));
    });
    globals_->vars["Ceil"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("ceil: argument is not a float");
        return Value::integer(checkedFloatToInt(std::ceil(a[0].d), "ceil"));
    });
    globals_->vars["Round"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("round: argument is not a float");
        double d = std::round(a[0].d);
        return Value::integer(checkedFloatToInt(d, "round"));
    });
    globals_->vars["abs"] = globals_->vars["Abs"] = globals_->vars["__Abs"];
    globals_->vars["floor"] = globals_->vars["Floor"];
    globals_->vars["ceil"] = globals_->vars["Ceil"];
    globals_->vars["round"] = globals_->vars["Round"];
    globals_->vars["pow"] = globals_->vars["Pow"];
    globals_->vars["clamp"] = biFn({"x", "lo", "hi"}, [](std::vector<Value>& a) -> Value {
        auto number = [](const Value& v) -> double {
            if (v.k == VK::Int) return (double)v.i;
            if (v.k == VK::Float) return v.d;
            panicHere("clamp: expected numeric arguments");
        };
        double x = number(a[0]), lo = number(a[1]), hi = number(a[2]);
        if (lo > hi) panicHere("clamp: lower bound exceeds upper bound");
        return Value::floating(std::max(lo, std::min(x, hi)));
    });
    globals_->vars["is_even"] = biFn({"n"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int) panicHere("is_even: expected int");
        return Value::boolean((a[0].i % 2) == 0);
    });
    globals_->vars["is_odd"] = biFn({"n"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int) panicHere("is_odd: expected int");
        return Value::boolean((a[0].i % 2) != 0);
    });
    globals_->vars["RationalAdd"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n = a[0].num * a[1].den + a[1].num * a[0].den;
            int64_t d = a[0].den * a[1].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[0].k == VK::Rational) {
            int64_t n = a[0].num + a[1].i * a[0].den;
            int64_t d = a[0].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[1].k == VK::Rational) {
            int64_t n = a[0].i * a[1].den + a[1].num;
            int64_t d = a[1].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        // float + float → float
        double da = a[0].k == VK::Float ? a[0].d : (double)a[0].i;
        double db = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
        return Value::floating(da + db);
    });
    globals_->vars["RationalSub"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n = a[0].num * a[1].den - a[1].num * a[0].den;
            int64_t d = a[0].den * a[1].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[0].k == VK::Rational) {
            int64_t n = a[0].num - a[1].i * a[0].den;
            int64_t d = a[0].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[1].k == VK::Rational) {
            int64_t n = a[0].i * a[1].den - a[1].num;
            int64_t d = a[1].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        double da = a[0].k == VK::Float ? a[0].d : (double)a[0].i;
        double db = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
        return Value::floating(da - db);
    });
    globals_->vars["RationalMul"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n = a[0].num * a[1].num;
            int64_t d = a[0].den * a[1].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[0].k == VK::Rational) {
            int64_t n = a[0].num * a[1].i;
            int64_t d = a[0].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[1].k == VK::Rational) {
            int64_t n = a[0].i * a[1].num;
            int64_t d = a[1].den;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        double da = a[0].k == VK::Float ? a[0].d : (double)a[0].i;
        double db = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
        return Value::floating(da * db);
    });
    globals_->vars["RationalDiv"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            if (a[1].num == 0) panicHere("rational division by zero");
            int64_t n = a[0].num * a[1].den;
            int64_t d = a[0].den * a[1].num;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[0].k == VK::Rational) {
            if (a[1].i == 0) panicHere("rational division by zero");
            int64_t n = a[0].num;
            int64_t d = a[0].den * a[1].i;
            int64_t x = (n < 0 ? -n : n), y = (d < 0 ? -d : d);
            while (y) { int64_t t = y; y = x % y; x = t; }
            int64_t g = (x == 0 ? 1 : std::gcd(std::abs(n), std::abs(d)));
            n /= g; d /= g;
            if (d < 0) { n = -n; d = -d; }
            Value v; v.k = VK::Rational; v.num = n; v.den = d; return v;
        }
        if (a[1].k == VK::Rational) {
            // int / rational → float
            double da = (double)a[0].i;
            double db = (double)a[1].num / a[1].den;
            return Value::floating(da / db);
        }
        // float / float
        double da = a[0].k == VK::Float ? a[0].d : (double)a[0].i;
        double db = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
        if (db == 0.0) panicHere("float division by zero");
        return Value::floating(da / db);
    });
    globals_->vars["RationalPow"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Int) {
            int64_t e = a[1].i;
            i128 n = a[0].num, d = a[0].den;
            bool neg = e < 0;
            uint64_t ue = neg ? (uint64_t)(-(e + 1)) + 1 : (uint64_t)e;
            i128 rn = 1, rd = 1;
            for (uint64_t i = 0; i < ue; ++i) { rn *= n; rd *= d; }
            if (neg) { i128 t = rn; rn = rd; rd = t; }
            if (rd < 0) { rn = -rn; rd = -rd; }
            i128 x = rn < 0 ? -rn : rn, y = rd;
            while (y) { i128 t = y; y = x % y; x = t; }
            if (x) { rn /= x; rd /= x; }
            if (rn > INT64_MAX || rn < INT64_MIN || rd > INT64_MAX)
                panicHere("rational_pow: result out of range");
            Value v; v.k = VK::Rational;
            v.num = (int64_t)rn;
            v.den = (int64_t)rd;
            return v;
        }
        if (a[0].k == VK::Float && a[1].k == VK::Int) {
            return Value::floating(std::pow(a[0].d, (double)a[1].i));
        }
        if (a[0].k == VK::Float && a[1].k == VK::Float) {
            return Value::floating(std::pow(a[0].d, a[1].d));
        }
        double da = a[0].k == VK::Float ? a[0].d : (double)a[0].i;
        double db = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
        return Value::floating(std::pow(da, db));
    });
    globals_->vars["RationalEq"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            // compare normalized
            int64_t n1 = a[0].num, d1 = a[0].den;
            int64_t n2 = a[1].num, d2 = a[1].den;
            // cross-multiply
            int64_t lhs = n1 * d2;
            int64_t rhs = n2 * d1;
            return Value::boolean(lhs == rhs);
        }
        if (a[0].k == VK::Rational) {
            // compare rational with float → convert rational to float
            double rv = (double)a[0].num / a[0].den;
            return Value::boolean(rv == a[1].d);
        }
        if (a[1].k == VK::Rational) {
            double rv = (double)a[1].num / a[1].den;
            return Value::boolean(a[0].d == rv);
        }
        // float == float
        return Value::boolean(a[0].d == a[1].d);
    });
    globals_->vars["RationalNe"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n1 = a[0].num, d1 = a[0].den;
            int64_t n2 = a[1].num, d2 = a[1].den;
            int64_t lhs = n1 * d2;
            int64_t rhs = n2 * d1;
            return Value::boolean(lhs != rhs);
        }
        if (a[0].k == VK::Rational) {
            double rv = (double)a[0].num / a[0].den;
            return Value::boolean(rv != a[1].d);
        }
        if (a[1].k == VK::Rational) {
            double rv = (double)a[1].num / a[1].den;
            return Value::boolean(a[0].d != rv);
        }
        return Value::boolean(a[0].d != a[1].d);
    });
    globals_->vars["RationalLt"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n1 = a[0].num, d1 = a[0].den;
            int64_t n2 = a[1].num, d2 = a[1].den;
            // a < b  ⇔  n1/d1 < n2/d2  ⇔  n1*d2 < n2*d1  (denoms > 0 guaranteed)
            int64_t lhs = n1 * d2;
            int64_t rhs = n2 * d1;
            return Value::boolean(lhs < rhs);
        }
        if (a[0].k == VK::Rational) {
            double rv = (double)a[0].num / a[0].den;
            return Value::boolean(rv < a[1].d);
        }
        if (a[1].k == VK::Rational) {
            double rv = (double)a[1].num / a[1].den;
            return Value::boolean(a[0].d < rv);
        }
        return Value::boolean(a[0].d < a[1].d);
    });
    globals_->vars["RationalLe"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n1 = a[0].num, d1 = a[0].den;
            int64_t n2 = a[1].num, d2 = a[1].den;
            int64_t lhs = n1 * d2;
            int64_t rhs = n2 * d1;
            return Value::boolean(lhs <= rhs);
        }
        if (a[0].k == VK::Rational) {
            double rv = (double)a[0].num / a[0].den;
            return Value::boolean(rv <= a[1].d);
        }
        if (a[1].k == VK::Rational) {
            double rv = (double)a[1].num / a[1].den;
            return Value::boolean(a[0].d <= rv);
        }
        return Value::boolean(a[0].d <= a[1].d);
    });
    globals_->vars["RationalGt"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n1 = a[0].num, d1 = a[0].den;
            int64_t n2 = a[1].num, d2 = a[1].den;
            int64_t lhs = n1 * d2;
            int64_t rhs = n2 * d1;
            return Value::boolean(lhs > rhs);
        }
        if (a[0].k == VK::Rational) {
            double rv = (double)a[0].num / a[0].den;
            return Value::boolean(rv > a[1].d);
        }
        if (a[1].k == VK::Rational) {
            double rv = (double)a[1].num / a[1].den;
            return Value::boolean(a[0].d > rv);
        }
        return Value::boolean(a[0].d > a[1].d);
    });
    globals_->vars["RationalGe"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Rational && a[1].k == VK::Rational) {
            int64_t n1 = a[0].num, d1 = a[0].den;
            int64_t n2 = a[1].num, d2 = a[1].den;
            int64_t lhs = n1 * d2;
            int64_t rhs = n2 * d1;
            return Value::boolean(lhs >= rhs);
        }
        if (a[0].k == VK::Rational) {
            double rv = (double)a[0].num / a[0].den;
            return Value::boolean(rv >= a[1].d);
        }
        if (a[1].k == VK::Rational) {
            double rv = (double)a[1].num / a[1].den;
            return Value::boolean(a[0].d >= rv);
        }
        return Value::boolean(a[0].d >= a[1].d);
    });
    globals_->vars["Exp"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("exp: argument is not a float");
        return Value::floating(std::exp(a[0].d));
    });
    globals_->vars["Log"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("log: argument is not a float");
        return Value::floating(std::log(a[0].d));
    });
    globals_->vars["Log2"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("log2: argument is not a float");
        return Value::floating(std::log2(a[0].d));
    });
    globals_->vars["Log10"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("log10: argument is not a float");
        return Value::floating(std::log10(a[0].d));
    });
    globals_->vars["Sin"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("sin: argument is not a float");
        return Value::floating(std::sin(a[0].d));
    });
    globals_->vars["Cos"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("cos: argument is not a float");
        return Value::floating(std::cos(a[0].d));
    });
    globals_->vars["Tan"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("tan: argument is not a float");
        return Value::floating(std::tan(a[0].d));
    });
    globals_->vars["Sinh"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("sinh: argument is not a float");
        return Value::floating(std::sinh(a[0].d));
    });
    globals_->vars["Cosh"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("cosh: argument is not a float");
        return Value::floating(std::cosh(a[0].d));
    });
    globals_->vars["Tanh"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float) panicHere("tanh: argument is not a float");
        return Value::floating(std::tanh(a[0].d));
    });
    globals_->vars["CopySign"] = biFn({"x", "y"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float || a[1].k != VK::Float) panicHere("copysign: both arguments must be floats");
        double sign = (a[1].d >= 0.0) ? 1.0 : -1.0;
        return Value::floating(std::copysign(a[0].d, sign));
    });
    globals_->vars["Pow"] = biFn({"x", "y"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Float || a[1].k != VK::Float) panicHere("pow: both arguments must be floats");
        return Value::floating(std::pow(a[0].d, a[1].d));
    });
    // The lowercase alias must be installed after the canonical callable;
    // initialization order otherwise copies the prelude's empty placeholder.
    globals_->vars["pow"] = globals_->vars["Pow"];
    globals_->vars["Ord"] = biFn({"c"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Char) return Value::integer((int64_t)a[0].ch);
        if (a[0].k == VK::Str && !a[0].s.empty())
            return Value::integer((int64_t)(unsigned char)a[0].s[0]);
        panicHere("ord() expects a char");
    });
    globals_->vars["typeof"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        return Value::str(typeName(a[0]));
    });
    globals_->vars["Chr"] = biFn({"n"}, [](std::vector<Value>& a) -> Value {
        int64_t n = a[0].k == VK::Int ? a[0].i : 0;
        if (!kirn::isUnicodeScalar((char32_t)n))
            panicHere("chr() argument is not a Unicode scalar value");
        return Value::chr((char32_t)n);
    });
    globals_->vars["ord"] = globals_->vars["Ord"];
    globals_->vars["chr"] = globals_->vars["Chr"];
    auto charArg = [](const std::vector<Value>& a, const char* name) -> char32_t {
        if (a.empty() || a[0].k != VK::Char) panicHere(std::string(name) + "() expects a char");
        return a[0].ch;
    };
    globals_->vars["IsAlpha"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::boolean(kirn::unicode::isAlpha(charArg(a, "is_alpha")));
    });
    globals_->vars["IsDigit"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::boolean(kirn::unicode::isDigit(charArg(a, "is_digit")));
    });
    globals_->vars["IsSpace"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::boolean(kirn::unicode::isSpace(charArg(a, "is_space")));
    });
    globals_->vars["IsUpper"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::boolean(kirn::unicode::isUpper(charArg(a, "is_upper")));
    });
    globals_->vars["IsLower"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::boolean(kirn::unicode::isLower(charArg(a, "is_lower")));
    });
    globals_->vars["ToUpper"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::str(toStr(Value::chr(kirn::unicode::toUpper(charArg(a, "to_upper")))));
    });
    globals_->vars["ToLower"] = biFn({"c"}, [charArg](std::vector<Value>& a) -> Value {
        return Value::str(toStr(Value::chr(kirn::unicode::toLower(charArg(a, "to_lower")))));
    });

    globals_->vars["assert"] =
        biFn({"cond"}, [](std::vector<Value>& a) -> Value {
            if (a[0].k != VK::Bool || !a[0].b) panicHere("assertion failed");
            return Value::none();
        });
    globals_->vars["assert_eq"] =
        biFn({"a", "b"}, [this](std::vector<Value>& a) -> Value {
            if (!valuesEqual(a[0], a[1]))
                panicHere("assertion failed: " + toStr(a[0]) + " != " +
                          toStr(a[1]));
            return Value::none();
        });

    // POWER_PLAN §6 async-channel prelude. The `async` namespace cannot be
    // used as an identifier because it is a language keyword, so these plain
    // constructors delegate to the canonical pat.sync implementations.
    auto syncCtor = [this](const std::string& name,
                           std::vector<Value> args) -> Value {
        Value mod = loadModuleFile("pat.sync");
        Value fn = moduleMember(mod.typeName, name);
        return callValue(fn, std::move(args), 0, 0);
    };
    globals_->vars["oneshot"] = biFn({}, [syncCtor](std::vector<Value>&) mutable {
        return syncCtor("Oneshot", {});
    });
    globals_->vars["broadcast"] = biFn({"capacity"}, [syncCtor](std::vector<Value>& a) mutable {
        return syncCtor("Broadcast", {a[0]});
    });
    globals_->vars["watch"] = biFn({"initial"}, [syncCtor](std::vector<Value>& a) mutable {
        return syncCtor("Watch", {a[0]});
    });
    globals_->vars["mpsc"] = biFn({"capacity"}, [syncCtor](std::vector<Value>& a) mutable {
        return syncCtor("Mpsc", {a[0]});
    });
    globals_->vars["unbounded"] = biFn({}, [syncCtor](std::vector<Value>&) mutable {
        return syncCtor("Unbounded", {});
    });

    globals_->vars["range"] = biFn({"start", "stop"},
                                   [](std::vector<Value>& a) -> Value {
                                       if (a.size() == 1)
                                           return Value::rangeV(0, a[0].i, false);
                                       return Value::rangeV(a[0].i, a[1].i, false);
                                   });

    auto makeSlice = [](std::vector<Value>& a) -> Value {
        auto has = [](const Value& v) { return v.k != VK::None; };
        auto asInt = [](const Value& v, const char* what) -> int64_t {
            if (v.k != VK::Int) panicHere(std::string("slice ") + what + " must be an integer or none");
            return v.i;
        };
        if (a.size() == 1)
            return Value::sliceV(0, false, asInt(a[0], "stop"), true, 1, false);
        if (a.size() == 2)
            return Value::sliceV(has(a[0]) ? asInt(a[0], "start") : 0,
                                 has(a[0]), has(a[1]) ? asInt(a[1], "stop") : 0,
                                 has(a[1]), 1, false);
        return Value::sliceV(a.size() > 0 && has(a[0]) ? asInt(a[0], "start") : 0,
                             a.size() > 0 && has(a[0]),
                             a.size() > 1 && has(a[1]) ? asInt(a[1], "stop") : 0,
                             a.size() > 1 && has(a[1]),
                             a.size() > 2 && has(a[2]) ? asInt(a[2], "step") : 1,
                             a.size() > 2 && has(a[2]));
    };
    globals_->vars["slice"] = biFn({"start", "stop", "step"}, makeSlice);
    globals_->vars["make_slice"] = biFn({"start", "stop", "step"}, makeSlice);
    globals_->vars["ellipsis"] = Value::ellipsisV();

    globals_->vars["panic"] = biFn({"msg"}, [](std::vector<Value>& a) -> Value {
        panicHere(toStr(a[0]));
    });

    globals_->vars["catch_panic"] = biFn({"fn"}, [this](std::vector<Value>& a) -> Value {
        try {
            Value r = callValue(a[0], {}, 0, 0);
            return Value::resultOk(std::move(r));
        } catch (const PanicSignal& p) {
            return Value::resultErr(Value::str(p.msg));
        }
    });

    // POWER_PLAN §6 prelude: reachable with no `import pat.error;`. bail/ensure
    // mirror error.bail / error.ensure exactly (same SignalRaise payload), and
    // ok/err make the checker's predeclared `result` variants constructible.
    globals_->vars["bail"] = biFn({"msg"}, [](std::vector<Value>& a) -> Value {
        throw SignalRaise{Value::resultErr(
            mkError(toStr(a.empty() ? Value::none() : a[0]),
                    Value::none(), Value::none()))};
    });
    globals_->vars["ensure"] = biFn({"cond", "msg"},
                                    [](std::vector<Value>& a) -> Value {
        if (a.size() < 2 || !truthy(a[0]))
            throw SignalRaise{Value::resultErr(
                mkError(toStr(a.size() > 1 ? a[1]
                                           : (a.empty() ? Value::none() : a[0])),
                        Value::none(), Value::none()))};
        return Value::none();
    });
    globals_->vars["ok"] = biFn({"v"}, [](std::vector<Value>& a) -> Value {
        return Value::resultOk(a.empty() ? Value::none() : a[0]);
    });
    globals_->vars["err"] = biFn({"v"}, [](std::vector<Value>& a) -> Value {
        return Value::resultErr(a.empty() ? Value::none() : a[0]);
    });

    // extern printf/strlen resolve here (extern FuncDefs are never registered)
    globals_->vars["printf"] = biFn({"fmt"}, [](std::vector<Value>& a) -> Value {
        const Value& fv = a[0];
        std::string fmt = fv.k == VK::Ptr || fv.k == VK::Str ? fv.s : toStr(fv);
        std::string out;
        size_t argi = 1;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] != '%') { out += fmt[i]; continue; }
            if (i + 1 < fmt.size() && fmt[i + 1] == '%') { out += '%'; ++i; continue; }
            size_t j = i + 1;
            while (j < fmt.size() &&
                   !strchr("sdifuzgcxX", fmt[j]))
                ++j;
            if (j >= fmt.size()) { out += fmt[i]; break; }
            std::string spec = fmt.substr(i + 1, j - i - 1);
            char conv = fmt[j];
            i = j;
            const Value& av = argi < a.size() ? a[argi++] : Value::none();
            if (conv == 's' || conv == 'c') {
                out += av.k == VK::Ptr ? av.s : toStr(av);
            } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'z' ||
                       conv == 'x' || conv == 'X') {
                long long n = av.k == VK::Int ? av.i : 0;
                char buf[64];
                snprintf(buf, sizeof buf, ("%ll" + spec + "d").c_str(), n);
                out += buf;
            } else if (conv == 'g' || conv == 'f') {
                double d = av.k == VK::Float ? av.d
                           : av.k == VK::Int ? (double)av.i : 0.0;
                char buf[64];
                snprintf(buf, sizeof buf, ("%" + spec + conv).c_str(), d);
                out += buf;
            }
        }
        fputs(out.c_str(), stdout);
        return Value::integer((int64_t)out.size());
    });

    globals_->vars["strlen"] = biFn({"s"}, [](std::vector<Value>& a) -> Value {
        const Value& p = a[0];
        return Value::integer(p.k == VK::Ptr ? (int64_t)strlen(p.s.c_str())
                                             : (int64_t)p.s.size());
    });
    globals_->vars["input"] = biFn({"prompt"}, [](std::vector<Value>& a) -> Value {
        if (!a.empty()) { std::cout << toStr(a[0]) << std::flush; }
        std::string line;
        if (!std::getline(std::cin, line)) return Value::str("");
        return Value::str(std::move(line));
    });
    globals_->vars["read_file"] = biFn({"path"}, [](std::vector<Value>& a) -> Value {
        std::ifstream in(toStr(a[0]), std::ios::binary);
        if (!in) panicHere("read_file: cannot open '" + toStr(a[0]) + "'");
        std::ostringstream buf;
        buf << in.rdbuf();
        return Value::str(buf.str());
    });
    globals_->vars["read_lines"] = biFn({"path"}, [](std::vector<Value>& a) -> Value {
        auto in = std::make_shared<std::ifstream>(toStr(a[0]), std::ios::binary);
        if (!*in) panicHere("read_lines: cannot open '" + toStr(a[0]) + "'");
        auto state = std::make_shared<GeneratorState>();
        state->pull = [in](Value& out) {
            std::string line;
            if (!std::getline(*in, line)) return false;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            out = Value::str(std::move(line));
            return true;
        };
        state->closer = [in] { in->close(); };
        return Value::lazyGen(std::move(state));
    });
    globals_->vars["write_file"] = biFn({"path", "data"}, [](std::vector<Value>& a) -> Value {
        std::ofstream out(toStr(a[0]), std::ios::binary | std::ios::trunc);
        if (!out) panicHere("write_file: cannot open '" + toStr(a[0]) + "'");
        out << toStr(a[1]);
        if (!out) panicHere("write_file: write failed");
        return Value::none();
    });
    globals_->vars["sleep"] = biFn({"ms"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int || a[0].i < 0) panicHere("sleep: milliseconds must be non-negative");
        std::this_thread::sleep_for(std::chrono::milliseconds(a[0].i));
        return Value::none();
    });

    // ---- WHY-1 / SP-8: batteries-included conversion & type builtins --------
    globals_->vars["Str"] = biFn({"x", "base"}, [](std::vector<Value>& a) -> Value {
        if (a.size() >= 2 && a[0].k != VK::Float && a[1].k == VK::Int) {
            int64_t base = a[1].i;
            if (base < 2 || base > 36) panicHere("str(): base must be in 2..36");
            bignum::Big b = (a[0].k == VK::BigInt)
                                ? bignum::Big{}
                                : bignum::fromI64(a[0].i);
            if (a[0].k == VK::BigInt) {
                b.neg = a[0].neg;
                if (a[0].limbs) b.limbs = *a[0].limbs;
            }
            return Value::str(b.toStringBase((unsigned)base));
        }
        return Value::str(toStr(a[0]));
    });
    globals_->vars["Int"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        const Value& v = a[0];
        if (v.k == VK::Int) return v;
        if (v.k == VK::Float) return Value::integer(checkedFloatToInt(v.d, "int"));
        if (v.k == VK::Bool) return Value::integer(v.b ? 1 : 0);
        if (v.k == VK::Char) return Value::integer((int64_t)v.ch);
        if (v.k == VK::BigInt) {
            if (!v.limbs || v.limbs->empty()) return Value::integer(0);
            uint64_t lo = (*v.limbs)[0];
            int64_t r = (int64_t)lo;
            if (v.neg) r = -r;
            return Value::integer(r);
        }
        if (v.k == VK::Rational) {
            int64_t q = (v.num >= 0 ? v.num : -v.num) / v.den;
            return Value::integer(v.num >= 0 ? q : -q);
        }
        if (v.k == VK::Str) {
            try { return Value::integer(std::stoll(v.s)); }
            catch (...) { panicHere("int(): cannot parse '" + v.s + "'"); }
        }
        panicHere("int(): unsupported operand");
    });
    globals_->vars["Float"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        const Value& v = a[0];
        if (v.k == VK::Float) return v;
        if (v.k == VK::Int) return Value::floating((double)v.i);
        if (v.k == VK::Bool) return Value::floating(v.b ? 1.0 : 0.0);
        if (v.k == VK::BigInt) {
            bignum::Big b;
            b.neg = v.neg;
            if (v.limbs) b.limbs = *v.limbs;
            return Value::floating(std::stod(b.toString()));
        }
        if (v.k == VK::Rational)
            return Value::floating((double)v.num / (double)v.den);
        if (v.k == VK::Str) {
            try { return Value::floating(std::stod(v.s)); }
            catch (...) { panicHere("float(): cannot parse '" + v.s + "'"); }
        }
        panicHere("float(): unsupported operand");
    });
    globals_->vars["HexDigits"] = biFn({"x", "n"}, [](std::vector<Value>& a) -> Value {
        int64_t n = a[1].i;
        uint64_t u = 0;
        if (a[0].k == VK::BigInt) {
            u = (a[0].limbs && !a[0].limbs->empty()) ? (*a[0].limbs)[0] : 0;
        } else {
            u = (uint64_t)a[0].i;
        }
        std::string out;
        for (int64_t i = n - 1; i >= 0; --i) {
            int nib = (i >= 0 && i < 16) ? (int)((u >> (4 * i)) & 0xf) : 0;
            out += "0123456789abcdef"[nib];
        }
        return Value::str(out);
    });
    globals_->vars["ToBytes"] = biFn({"x", "len", "endian"}, [](std::vector<Value>& a) -> Value {
        if (a.size() < 2) panicHere("to_bytes: missing length argument");
        int64_t n = a[1].i;
        if (n < 0) panicHere("to_bytes: length must be non-negative");
        std::vector<uint8_t> bytes((size_t)n, 0);
        if (a[0].k == VK::BigInt) {
            std::vector<uint64_t> L =
                a[0].limbs ? *a[0].limbs : std::vector<uint64_t>();
            std::vector<uint8_t> mag;
            for (uint64_t l : L)
                for (int i = 0; i < 8; ++i) mag.push_back((uint8_t)((l >> (8 * i)) & 0xff));
            for (int64_t i = 0; i < n && i < (int64_t)mag.size(); ++i) bytes[i] = mag[i];
            if (a[0].neg) {
                int carry = 1;
                for (int64_t i = 0; i < n; ++i) {
                    int x = (uint8_t)~bytes[i] + carry;
                    bytes[i] = (uint8_t)x;
                    carry = x >> 8;
                }
            }
        } else {
            uint64_t u = (uint64_t)a[0].i;
            for (int64_t i = 0; i < n; ++i) bytes[i] = (uint8_t)((u >> (8 * i)) & 0xff);
        }
        if (a.size() > 2 && a[2].k == VK::Str && a[2].s == "big")
            std::reverse(bytes.begin(), bytes.end());
        std::string s(bytes.begin(), bytes.end());
        Value b = Value::str(s);
        b.k = VK::Bytes;
        return b;
    });
    globals_->vars["hex_digits"] = globals_->vars["HexDigits"];
    globals_->vars["to_bytes"] = globals_->vars["ToBytes"];
    globals_->vars["FromBytes"] = biFn({"b"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Bytes && a[0].k != VK::Str)
            panicHere("from_bytes: expected bytes");
        const std::string& s = a[0].s;
        size_t nb = s.size();
        bool neg = nb > 0 && ((uint8_t)s[nb - 1] & 0x80);
        if (nb == 0) return Value::integer(0);
        if (nb <= 8) {
            std::vector<uint8_t> tmp(s.begin(), s.end());
            if (neg) {
                int carry = 1;
                for (size_t i = 0; i < nb; ++i) {
                    int x = (uint8_t)~tmp[i] + carry;
                    tmp[i] = (uint8_t)x;
                    carry = x >> 8;
                }
            }
            uint64_t u = 0;
            for (size_t i = 0; i < nb; ++i)
                u |= (uint64_t)tmp[i] << (8 * i);
            int64_t r = (int64_t)u;
            if (neg) r = -r;
            return Value::integer(r);
        }
        std::vector<uint8_t> tmp(s.begin(), s.end());
        if (neg) {
            int carry = 1;
            for (size_t i = 0; i < nb; ++i) {
                int x = (uint8_t)~tmp[i] + carry;
                tmp[i] = (uint8_t)x;
                carry = x >> 8;
            }
        }
        std::vector<uint64_t> limbs;
        for (size_t i = 0; i < nb; i += 8) {
            uint64_t l = 0;
            for (size_t j = 0; j < 8 && i + j < nb; ++j)
                l |= (uint64_t)tmp[i + j] << (8 * j);
            limbs.push_back(l);
        }
        while (!limbs.empty() && limbs.back() == 0) limbs.pop_back();
        Value v;
        v.k = VK::BigInt;
        v.neg = neg && !limbs.empty();
        v.limbs = std::make_shared<std::vector<uint64_t>>(std::move(limbs));
        return v;
    });
    globals_->vars["from_bytes"] = globals_->vars["FromBytes"];
    // M7: bytes / bytearray / memoryview construction + hex helpers.
    globals_->vars["bytes"] = globals_->vars["__Bytes"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k == VK::None) {
            Value v = Value::str(""); v.k = VK::Bytes; return v;
        }
        if (a[0].k == VK::Bytes) return a[0];
        std::string s;
        if (a[0].k == VK::ByteArray) s = a[0].bstr ? *a[0].bstr : "";
        else if (a[0].k == VK::View) s = bytesData(a[0]);
        else if (a[0].k == VK::Str) s = a[0].s;
        else if (a[0].k == VK::List) {
            for (auto& e : *a[0].vec) s.push_back((char)(e.i & 0xff));
        } else {
            panicHere("bytes(): unsupported operand");
        }
        Value v = Value::str(std::move(s)); v.k = VK::Bytes; return v;
    });
    globals_->vars["Bytes"] = globals_->vars["bytes"];
    globals_->vars["Char"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Char) return a[0];
        if (a[0].k == VK::Int && kirn::isUnicodeScalar((char32_t)a[0].i))
            return Value::chr((char32_t)a[0].i);
        if (a[0].k == VK::Str && !a[0].s.empty())
            return Value::chr((unsigned char)a[0].s[0]);
        panicHere("Char(): expected a Unicode scalar or non-empty string");
    });
    globals_->vars["list"] = biFn({"x"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::List) return a[0];
        std::vector<Value> out;
        iterateSeq(a[0], [&](Value& v, Env&) { out.push_back(v); return true; }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["tuple"] = biFn({"x"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Tuple) return a[0];
        std::vector<Value> out;
        iterateSeq(a[0], [&](Value& v, Env&) { out.push_back(v); return true; }, globals_);
        return Value::tuple(std::move(out));
    });
    globals_->vars["set"] = biFn({"x"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Set) return a[0];
        std::vector<Value> out;
        iterateSeq(a[0], [&](Value& v, Env&) {
            for (const auto& old : out) if (valuesEqual(old, v)) return true;
            out.push_back(v);
            return true;
        }, globals_);
        return Value::set(std::move(out));
    });
    globals_->vars["dict"] = biFn({"x"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Dict) return a[0];
        Value out = Value::dict();
        iterateSeq(a[0], [&](Value& v, Env&) {
            if (v.k != VK::Tuple || !v.vec || v.vec->size() != 2)
                panicHere("dict(): expected key/value pairs");
            out.map->push_back({(*v.vec)[0], (*v.vec)[1]});
            return true;
        }, globals_);
        return out;
    });
    globals_->vars["bytearray"] = globals_->vars["__ByteArray"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        std::string s;
        if (!a.empty()) {
            if (a[0].k == VK::Bytes) s = a[0].s;
            else if (a[0].k == VK::ByteArray) s = a[0].bstr ? *a[0].bstr : "";
            else if (a[0].k == VK::View) s = bytesData(a[0]);
            else if (a[0].k == VK::Str) s = a[0].s;
            else if (a[0].k == VK::Int) s = std::string((size_t)a[0].i, '\0');
            else if (a[0].k == VK::List) {
                for (auto& e : *a[0].vec) s.push_back((char)(e.i & 0xff));
            } else {
                panicHere("bytearray(): unsupported operand");
            }
        }
        return Value::byteArray(std::move(s));
    });
    globals_->vars["memoryview"] = globals_->vars["__MemoryView"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a.empty()) panicHere("memoryview() expects an argument");
        if (a[0].k == VK::Bytes) {
            auto buf = std::make_shared<std::string>(a[0].s);
            return Value::view(std::move(buf), 0, a[0].s.size(), true);
        }
        if (a[0].k == VK::ByteArray) {
            if (!a[0].bstr)
                return Value::view(std::make_shared<std::string>(), 0, 0, false);
            return Value::view(a[0].bstr, 0, a[0].bstr->size(), false);
        }
        if (a[0].k == VK::View) return a[0];
        panicHere("memoryview(): expected bytes or bytearray");
    });
    auto pointerWrap = [](const std::string& kind, std::vector<Value>& a) -> Value {
        if (a.empty()) panicHere(kind + "() expects a value");
        Value h; h.k = VK::Heap; h.heap = std::make_shared<HeapObj>(); h.heap->typeName = kind;
        h.heap->fields.emplace_back("value", a[0]);
        registerHeapObject(h.heap);
        return h;
    };
    globals_->vars["box"] = biFn({"value"}, [pointerWrap](std::vector<Value>& a) { return pointerWrap("box", a); });
    globals_->vars["box_ptr"] = globals_->vars["box"];
    globals_->vars["rc"] = biFn({"value"}, [pointerWrap](std::vector<Value>& a) { return pointerWrap("rc", a); });
    globals_->vars["arc"] = biFn({"value"}, [pointerWrap](std::vector<Value>& a) { return pointerWrap("arc", a); });
    globals_->vars["cell"] = biFn({"value"}, [pointerWrap](std::vector<Value>& a) { return pointerWrap("cell", a); });
    globals_->vars["ref_cell"] = biFn({"value"}, [pointerWrap](std::vector<Value>& a) { return pointerWrap("ref_cell", a); });
    globals_->vars["fromhex"] = globals_->vars["FromHex"] = biFn({"s"}, [](std::vector<Value>& a) -> Value {
        std::string s = a[0].k == VK::Str ? a[0].s
                      : a[0].k == VK::Bytes ? a[0].s : "";
        std::string out;
        int hi = -1;
        for (char c : s) {
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
            else panicHere("fromhex(): invalid hex digit");
            if (hi < 0) hi = d;
            else { out.push_back((char)((hi << 4) | d)); hi = -1; }
        }
        if (hi >= 0) panicHere("fromhex(): odd number of hex digits");
        Value v = Value::str(std::move(out)); v.k = VK::Bytes; return v;
    });
    globals_->vars["Bool"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        return Value::boolean(truthy(a[0]));
    });
    globals_->vars["type"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        return Value::str(typeName(a[0]));
    });

    // sizeof(T) / alignof(T): T is a type reference (a struct/enum type name
    // resolved to a `__struct__:`/`__enum__:` module, or a plain string name).
    // Scalar spellings are baked by the parser; struct layouts are computed
    // from the declaration table (see layoutSizeBytes).
    globals_->vars["sizeof"] = biFn({"t"}, [this](std::vector<Value>& a) -> Value {
        if (a.empty()) return Value::integer(0);
        std::string tn = typeRefName(a[0]);
        auto ty = ast::Type::makeName(tn, {});
        return Value::integer(layoutSizeBytes(ty, structs_, 0));
    });
    globals_->vars["alignof"] = biFn({"t"}, [this](std::vector<Value>& a) -> Value {
        if (a.empty()) return Value::integer(0);
        std::string tn = typeRefName(a[0]);
        auto ty = ast::Type::makeName(tn, {});
        return Value::integer(layoutAlignBytes(ty, structs_, 0));
    });
    globals_->vars["offset_of"] = biFn({"t", "field"}, [this](std::vector<Value>& a) -> Value {
        if (a.size() < 2 || a[1].k != VK::Str)
            panicHere("offset_of expects a type and field name");
        return Value::integer(layoutFieldOffset(typeRefName(a[0]), a[1].s,
                                                structs_));
    });
    // v1 address handles preserve the lvalue's value identity; native FFI
    // pointers remain explicit VK::Ptr values. This keeps `&addr(x)` and
    // pointer casts useful without exposing interpreter object addresses.
    globals_->vars["addr"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        return a.empty() ? Value::none() : a[0];
    });

    // repr(x): debug/typed string form (quotes strings, shows containers/fields).
    globals_->vars["repr"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        return Value::str(repr(a[0]));
    });

    globals_->vars["gc_collect"] = biFn({}, [this](std::vector<Value>&) -> Value {
        return Value::integer(static_cast<int64_t>(collectGc()));
    });

    // drop(x): early, explicit release of a resource (MISSING_PLAN M4, Rust
    // mem::drop). Calls the value's drop/__del__/exit/__exit if it has one.
    // Values use copy semantics, so the binding stays readable; `drop` only
    // runs the release hook ahead of the enclosing scope.
    globals_->vars["drop"] = biFn({"x"}, [this](std::vector<Value>& a) -> Value {
        if (!a.empty() && a[0].k == VK::FfiHandle)
            ffiHandles_.release(a[0].ffiHandle);
        else if (!a.empty()) releaseValue(a[0]);
        return Value::none();
    });

    // ---- WHY-1 / SP-8: collection & iteration builtins ----------------------
    globals_->vars["sum"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a[0];
        Value acc = Value::integer(0);
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            numericAdd(acc, item);
            return true;
        }, globals_);
        return acc;
    });
    globals_->vars["Min"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a[0];
        bool first = true; Value best;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            if (first) { best = item; first = false; }
            else if (valLess(item, best)) best = item;
            return true;
        }, globals_);
        if (first) panicHere("min(): empty sequence");
        return best;
    });
    globals_->vars["Max"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a[0];
        bool first = true; Value best;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            if (first) { best = item; first = false; }
            else if (valLess(best, item)) best = item;
            return true;
        }, globals_);
        if (first) panicHere("max(): empty sequence");
        return best;
    });
    globals_->vars["any"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a.size() > 1 ? a[1] : a[0];
        const bool usePredicate = a.size() > 1;
        bool r = false;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            Value candidate = usePredicate ? callValue(a[0], {item}, 0, 0) : item;
            if (truthy(candidate)) { r = true; return false; }
            return true;
        }, globals_);
        return Value::boolean(r);
    });
    globals_->vars["all"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a.size() > 1 ? a[1] : a[0];
        const bool usePredicate = a.size() > 1;
        bool r = true;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            Value candidate = usePredicate ? callValue(a[0], {item}, 0, 0) : item;
            if (!truthy(candidate)) { r = false; return false; }
            return true;
        }, globals_);
        return Value::boolean(r);
    });
    globals_->vars["sorted"] = biFn({"xs", "key", "reverse"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a[0];
        const Value key = a.size() > 1 ? a[1] : Value::none();
        const bool descending = a.size() > 2 && truthy(a[2]);
        std::vector<Value> out;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            out.push_back(item); return true;
        }, globals_);
        std::stable_sort(out.begin(), out.end(), [this, key, descending](const Value& x,
                                                                          const Value& y) {
            Value kx = key.k == VK::None ? x : callValue(key, {x}, 0, 0);
            Value ky = key.k == VK::None ? y : callValue(key, {y}, 0, 0);
            return descending ? valLess(ky, kx) : valLess(kx, ky);
        });
        return Value::list(std::move(out));
    });
    globals_->vars["reversed"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a[0];
        std::vector<Value> out;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            out.push_back(item); return true;
        }, globals_);
        std::reverse(out.begin(), out.end());
        return Value::list(std::move(out));
    });
    globals_->vars["enumerate"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& xs = a[0];
        std::vector<Value> out;
        int64_t i = 0;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            out.push_back(Value::tuple({Value::integer(i++), item}));
            return true;
        }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["zip"] = biFn({"a", "b"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> left, right;
        iterateSeq(a[0], [&](Value& v, Env&) -> bool { left.push_back(v); return true; }, globals_);
        iterateSeq(a[1], [&](Value& v, Env&) -> bool { right.push_back(v); return true; }, globals_);
        std::vector<Value> out;
        size_t n = std::min(left.size(), right.size());
        out.reserve(n);
        for (size_t i = 0; i < n; ++i)
            out.push_back(Value::tuple({left[i], right[i]}));
        return Value::list(std::move(out));
    });
    globals_->vars["keys"] = biFn({"d"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::Dict) panicHere("keys(): expected a dict");
        std::vector<Value> out;
        for (const auto& kv : *a[0].map) out.push_back(kv.first);
        return Value::list(std::move(out));
    });
    globals_->vars["values"] = biFn({"d"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::Dict) panicHere("values(): expected a dict");
        std::vector<Value> out;
        for (const auto& kv : *a[0].map) out.push_back(kv.second);
        return Value::list(std::move(out));
    });
    globals_->vars["items"] = biFn({"d"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::Dict) panicHere("items(): expected a dict");
        std::vector<Value> out;
        for (const auto& kv : *a[0].map)
            out.push_back(Value::tuple({kv.first, kv.second}));
        return Value::list(std::move(out));
    });
    globals_->vars["merge"] = biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
        if (a.size() < 2 || a[0].k != VK::Dict || a[1].k != VK::Dict)
            panicHere("merge(): expected two dicts");
        Value out = Value::dict();
        *out.map = *a[0].map;
        for (const auto& kv : *a[1].map) {
            bool replaced = false;
            for (auto& dst : *out.map) {
                if (valEq(dst.first, kv.first)) { dst.second = kv.second; replaced = true; break; }
            }
            if (!replaced) out.map->push_back(kv);
        }
        return out;
    });
    globals_->vars["update"] = biFn({"d", "other"}, [](std::vector<Value>& a) -> Value {
        if (a.size() < 2 || a[0].k != VK::Dict || a[1].k != VK::Dict)
            panicHere("update(): expected two dicts");
        for (const auto& kv : *a[1].map) {
            bool replaced = false;
            for (auto& dst : *a[0].map) {
                if (valEq(dst.first, kv.first)) { dst.second = kv.second; replaced = true; break; }
            }
            if (!replaced) a[0].map->push_back(kv);
        }
        return Value::none();
    });
    auto setOp = [](const Value& left, const Value& right, const char* op) -> Value {
        if (left.k != VK::Set || right.k != VK::Set)
            panicHere(std::string(op) + "(): expected two sets");
        std::vector<Value> out;
        for (const auto& x : *left.vec) {
            bool found = false;
            for (const auto& y : *right.vec) if (valEq(x, y)) { found = true; break; }
            if ((std::strcmp(op, "intersection") == 0 && found) ||
                (std::strcmp(op, "difference") == 0 && !found) ||
                (std::strcmp(op, "union") == 0)) out.push_back(x);
        }
        if (std::strcmp(op, "union") == 0)
            for (const auto& y : *right.vec) {
                bool found = false;
                for (const auto& x : out) if (valEq(x, y)) { found = true; break; }
                if (!found) out.push_back(y);
            }
        return makeSet(std::move(out));
    };
    globals_->vars["union"] = biFn({"a", "b"}, [setOp](std::vector<Value>& a) -> Value {
        return setOp(a[0], a[1], "union");
    });
    globals_->vars["intersection"] = biFn({"a", "b"}, [setOp](std::vector<Value>& a) -> Value {
        return setOp(a[0], a[1], "intersection");
    });
    globals_->vars["difference"] = biFn({"a", "b"}, [setOp](std::vector<Value>& a) -> Value {
        return setOp(a[0], a[1], "difference");
    });
    globals_->vars["take"] = biFn({"n", "xs"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int || a[0].i < 0) panicHere("take: n must be non-negative");
        std::vector<Value> out;
        int64_t i = 0;
        iterateSeq(a[1], [&](Value& v, Env&) -> bool {
            if (i++ >= a[0].i) return false;
            out.push_back(v); return true;
        }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["skip"] = biFn({"n", "xs"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int || a[0].i < 0) panicHere("skip: n must be non-negative");
        std::vector<Value> out;
        int64_t i = 0;
        iterateSeq(a[1], [&](Value& v, Env&) -> bool {
            if (i++ >= a[0].i) out.push_back(v);
            return true;
        }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["first"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        Value out = Value::none();
        iterateSeq(a[0], [&](Value& v, Env&) -> bool { out = v; return false; }, globals_);
        return out;
    });
    globals_->vars["last"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        Value out = Value::none();
        iterateSeq(a[0], [&](Value& v, Env&) -> bool { out = v; return true; }, globals_);
        return out;
    });
    globals_->vars["map"] = biFn({"f", "xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& f = a[0];
        const Value& xs = a[1];
        std::vector<Value> out;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            out.push_back(callValue(f, {item}, 0, 0));
            return true;
        }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["filter"] = biFn({"f", "xs"}, [this](std::vector<Value>& a) -> Value {
        const Value& f = a[0];
        const Value& xs = a[1];
        std::vector<Value> out;
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            if (truthy(callValue(f, {item}, 0, 0))) out.push_back(item);
            return true;
        }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["reduce"] = biFn({"f", "xs", "init"}, [this](std::vector<Value>& a) -> Value {
        const Value& f = a[0];
        const Value& xs = a[1];
        Value acc = a[2];
        iterateSeq(xs, [&](Value& item, Env&) -> bool {
            acc = callValue(f, {acc, item}, 0, 0);
            return true;
        }, globals_);
        return acc;
    });

    // ---- M8: deque / Counter + collection free-functions --------------------
    auto counterBump = [](Value& c, const Value& key, int64_t delta) {
        for (auto& kv : *c.map)
            if (valEq(kv.first, key)) {
                kv.second = Value::integer(kv.second.i + delta);
                return;
            }
        c.map->push_back({key, Value::integer(delta)});
    };
    globals_->vars["Deque"] = globals_->vars["deque"] =
        biFn({"xs", "maxlen"}, [this](std::vector<Value>& a) -> Value {
            int64_t maxlen = -1;
            if (a.size() > 1 && a[1].k == VK::Int) maxlen = a[1].i;
            std::vector<Value> out;
            if (!a.empty() && a[0].k != VK::None)
                iterateSeq(a[0], [&](Value& it, Env&) -> bool {
                    out.push_back(it); return true;
                }, globals_);
            if (maxlen >= 0 && (int64_t)out.size() > maxlen)
                out.erase(out.begin(),
                          out.begin() + ((int64_t)out.size() - maxlen));
            return Value::deque(std::move(out), maxlen);
        });
    globals_->vars["Counter"] = globals_->vars["counter"] =
        biFn({"xs"}, [this, counterBump](std::vector<Value>& a) -> Value {
            Value c = Value::counter();
            if (a.empty() || a[0].k == VK::None) return c;
            const Value& xs = a[0];
            if (xs.k == VK::Counter) { c.map = xs.map; return c; }
            if (xs.k == VK::Dict) {
                for (auto& kv : *xs.map)
                    c.map->push_back({kv.first,
                                      Value::integer(kv.second.k == VK::Int
                                                         ? kv.second.i : 1)});
                return c;
            }
            iterateSeq(xs, [&](Value& it, Env&) -> bool {
                counterBump(c, it, 1); return true;
            }, globals_);
            return c;
        });
    globals_->vars["group_by"] = biFn({"f", "xs"}, [this](std::vector<Value>& a) -> Value {
        Value out = Value::dict();
        if (a.size() < 2) return out;
        const Value& f = a[0];
        iterateSeq(a[1], [&](Value& it, Env&) -> bool {
            Value key = callValue(f, {it}, 0, 0);
            for (auto& kv : *out.map)
                if (valEq(kv.first, key)) { kv.second.vec->push_back(it); return true; }
            out.map->push_back({key, Value::list({it})});
            return true;
        }, globals_);
        return out;
    });
    globals_->vars["chunk"] = biFn({"xs", "n"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> out;
        if (a.size() < 2 || a[1].k != VK::Int || a[1].i <= 0) return Value::list(out);
        int64_t n = a[1].i;
        std::vector<Value> cur;
        iterateSeq(a[0], [&](Value& it, Env&) -> bool {
            cur.push_back(it);
            if ((int64_t)cur.size() == n) {
                out.push_back(Value::list(std::move(cur)));
                cur = {};
            }
            return true;
        }, globals_);
        if (!cur.empty()) out.push_back(Value::list(std::move(cur)));
        return Value::list(std::move(out));
    });
    globals_->vars["flatten"] = biFn({"xs"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> out;
        if (a.empty()) return Value::list(std::move(out));
        iterateSeq(a[0], [&](Value& it, Env&) -> bool {
            if (it.k == VK::List || it.k == VK::Tuple || it.k == VK::Set ||
                it.k == VK::Deque)
                for (auto& e : *it.vec) out.push_back(e);
            else
                out.push_back(it);
            return true;
        }, globals_);
        return Value::list(std::move(out));
    });
    globals_->vars["count"] = biFn({"xs", "x"}, [this](std::vector<Value>& a) -> Value {
        int64_t n = 0;
        if (a.size() < 2) return Value::integer(0);
        const Value& needle = a[1];
        iterateSeq(a[0], [&](Value& it, Env&) -> bool {
            if (valEq(it, needle)) ++n;
            return true;
        }, globals_);
        return Value::integer(n);
    });
    globals_->vars["find"] = biFn({"xs", "x"}, [this](std::vector<Value>& a) -> Value {
        if (a.size() < 2) return Value::integer(-1);
        const Value& needle = a[1];
        int64_t i = 0, found = -1;
        iterateSeq(a[0], [&](Value& it, Env&) -> bool {
            if (valEq(it, needle)) { found = i; return false; }
            ++i; return true;
        }, globals_);
        return Value::integer(found);
    });
    globals_->vars["binary_search"] = biFn({"xs", "x"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> v;
        if (a.empty()) return Value::integer(-1);
        iterateSeq(a[0], [&](Value& it, Env&) -> bool {
            v.push_back(it); return true;
        }, globals_);
        const Value& needle = a.size() > 1 ? a[1] : Value::none();
        size_t lo = 0, hi = v.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (valEq(v[mid], needle)) return Value::integer((int64_t)mid);
            if (valLess(v[mid], needle)) lo = mid + 1; else hi = mid;
        }
        return Value::integer(-1);
    });
    globals_->vars["partition"] = biFn({"f", "xs"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> yes, no;
        if (a.size() >= 2) {
            const Value& f = a[0];
            iterateSeq(a[1], [&](Value& it, Env&) -> bool {
                if (truthy(callValue(f, {it}, 0, 0))) yes.push_back(it);
                else no.push_back(it);
                return true;
            }, globals_);
        }
        return Value::tuple({Value::list(std::move(yes)), Value::list(std::move(no))});
    });
    globals_->vars["heappush"] = biFn({"h", "x"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::List) panicHere("heappush expects a list");
        a[0].vec->push_back(a.size() > 1 ? a[1] : Value::none());
        heapSiftUp(*a[0].vec, a[0].vec->size() - 1, false);
        return Value::none();
    });
    globals_->vars["heappop"] = biFn({"h"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::List || a[0].vec->empty())
            panicHere("heappop from empty heap");
        auto& h = *a[0].vec;
        Value top = h.front();
        h.front() = h.back();
        h.pop_back();
        if (!h.empty()) heapSiftDown(h, 0, false);
        return top;
    });
    globals_->vars["heapify"] = biFn({"h"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::List) panicHere("heapify expects a list");
        auto& h = *a[0].vec;
        if (h.size() > 1)
            for (size_t i = h.size() / 2; i-- > 0;) heapSiftDown(h, i, false);
        return Value::none();
    });
    globals_->vars["heappush_max"] = biFn({"h", "x"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::List) panicHere("heappush_max expects a list");
        a[0].vec->push_back(a.size() > 1 ? a[1] : Value::none());
        heapSiftUp(*a[0].vec, a[0].vec->size() - 1, true);
        return Value::none();
    });
    globals_->vars["heappop_max"] = biFn({"h"}, [](std::vector<Value>& a) -> Value {
        if (a.empty() || a[0].k != VK::List || a[0].vec->empty())
            panicHere("heappop_max from empty heap");
        auto& h = *a[0].vec;
        Value top = h.front();
        h.front() = h.back();
        h.pop_back();
        if (!h.empty()) heapSiftDown(h, 0, true);
        return top;
    });
    globals_->vars["nlargest"] = biFn({"n", "xs"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> v;
        if (a.size() > 1)
            iterateSeq(a[1], [&](Value& it, Env&) -> bool {
                v.push_back(it); return true;
            }, globals_);
        std::stable_sort(v.begin(), v.end(),
                         [](const Value& x, const Value& y) { return valLess(y, x); });
        int64_t n = (!a.empty() && a[0].k == VK::Int) ? a[0].i : (int64_t)v.size();
        if (n < 0) n = 0;
        if ((size_t)n < v.size()) v.resize((size_t)n);
        return Value::list(std::move(v));
    });
    globals_->vars["nsmallest"] = biFn({"n", "xs"}, [this](std::vector<Value>& a) -> Value {
        std::vector<Value> v;
        if (a.size() > 1)
            iterateSeq(a[1], [&](Value& it, Env&) -> bool {
                v.push_back(it); return true;
            }, globals_);
        std::stable_sort(v.begin(), v.end(),
                         [](const Value& x, const Value& y) { return valLess(x, y); });
        int64_t n = (!a.empty() && a[0].k == VK::Int) ? a[0].i : (int64_t)v.size();
        if (n < 0) n = 0;
        if ((size_t)n < v.size()) v.resize((size_t)n);
        return Value::list(std::move(v));
    });

    // ---- M9: `sync` primitives ---------------------------------------------
    globals_->vars["Mutex"] = syncCtorMutex();
    globals_->vars["RwMutex"] = syncCtorRwMutex();
    globals_->vars["RWLock"] = syncCtorRwMutex();
    globals_->vars["WaitGroup"] = syncCtorWaitGroup();
    globals_->vars["Once"] = syncCtorOnce();
    globals_->vars["Cond"] = syncCtorCond();
    globals_->vars["Atomic"] = syncCtorAtomic();
    globals_->vars["Barrier"] = biFn({"parties"}, syncCtorBarrier);
    globals_->vars["Semaphore"] = biFn({"permits"}, syncCtorSemaphore);

    // ---- WHY-1 / SP-8: string operations -----------------------------------
    globals_->vars["upper"] = biFn({"s"}, [](std::vector<Value>& a) -> Value {
        std::string out = a[0].s;
        for (auto& c : out) c = (char)std::toupper((unsigned char)c);
        return Value::str(out);
    });
    globals_->vars["lower"] = biFn({"s"}, [](std::vector<Value>& a) -> Value {
        std::string out = a[0].s;
        for (auto& c : out) c = (char)std::tolower((unsigned char)c);
        return Value::str(out);
    });
    globals_->vars["trim"] = biFn({"s"}, [](std::vector<Value>& a) -> Value {
        const std::string& s = a[0].s;
        size_t b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return Value::str("");
        size_t e = s.find_last_not_of(" \t\r\n");
        return Value::str(s.substr(b, e - b + 1));
    });
    globals_->vars["contains"] = biFn({"s", "sub"}, [](std::vector<Value>& a) -> Value {
        return Value::boolean(a[0].s.find(a[1].s) != std::string::npos);
    });
    globals_->vars["starts_with"] = biFn({"s", "prefix"}, [](std::vector<Value>& a) -> Value {
        const std::string& s = a[0].s;
        const std::string& p = a[1].s;
        return Value::boolean(s.size() >= p.size() && s.compare(0, p.size(), p) == 0);
    });
    globals_->vars["ends_with"] = biFn({"s", "suffix"}, [](std::vector<Value>& a) -> Value {
        const std::string& s = a[0].s;
        const std::string& p = a[1].s;
        return Value::boolean(s.size() >= p.size() &&
                              s.compare(s.size() - p.size(), p.size(), p) == 0);
    });
    globals_->vars["replace"] = biFn({"s", "from", "to"}, [](std::vector<Value>& a) -> Value {
        std::string s = a[0].s;
        const std::string& f = a[1].s;
        const std::string& t = a[2].s;
        if (f.empty()) return Value::str(s);
        size_t pos = 0;
        while ((pos = s.find(f, pos)) != std::string::npos) {
            s.replace(pos, f.size(), t);
            pos += t.size();
        }
        return Value::str(s);
    });
    globals_->vars["split"] = biFn({"s", "sep"}, [](std::vector<Value>& a) -> Value {
        const std::string& s = a[0].s;
        const std::string& sep = a[1].s;
        std::vector<Value> out;
        if (sep.empty()) {
            for (char c : s) out.push_back(Value::str(std::string(1, c)));
            return Value::list(std::move(out));
        }
        size_t pos = 0, start = 0;
        while ((pos = s.find(sep, start)) != std::string::npos) {
            out.push_back(Value::str(s.substr(start, pos - start)));
            start = pos + sep.size();
        }
        out.push_back(Value::str(s.substr(start)));
        return Value::list(std::move(out));
    });
    globals_->vars["join"] = biFn({"sep", "xs"}, [this](std::vector<Value>& a) -> Value {
        const std::string& sep = a[0].s;
        std::string out;
        bool first = true;
        iterateSeq(a[1], [&](Value& item, Env&) -> bool {
            if (!first) out += sep;
            out += toStr(item);
            first = false;
            return true;
        }, globals_);
        return Value::str(out);
    });

    // Native regular-expression substrate used by pat.regexp. The public
    // module remains Kirn while std::regex supplies real regex semantics.
    auto regexArgs = [](const std::vector<Value>& a) -> std::pair<std::string, std::string> {
        if (a.size() < 2 || a[0].k != VK::Str || a[1].k != VK::Str)
            panicHere("regexp: expected pattern and string");
        return {a[0].s, a[1].s};
    };
    globals_->vars["__regex_match"] = biFn({"pattern", "s"},
        [regexArgs](std::vector<Value>& a) -> Value {
            auto [pattern, s] = regexArgs(a);
            try { return Value::boolean(std::regex_match(s, std::regex(pattern))); }
            catch (const std::regex_error&) { panicHere("regexp: invalid pattern"); }
        });
    globals_->vars["__regex_find"] = biFn({"pattern", "s"},
        [regexArgs](std::vector<Value>& a) -> Value {
            auto [pattern, s] = regexArgs(a);
            try {
                std::smatch m;
                if (!std::regex_search(s, m, std::regex(pattern)))
                    return Value::integer(-1);
                return Value::integer((int64_t)m.position());
            } catch (const std::regex_error&) { panicHere("regexp: invalid pattern"); }
        });
    globals_->vars["__regex_search"] = biFn({"pattern", "s"},
        [regexArgs](std::vector<Value>& a) -> Value {
            auto [pattern, s] = regexArgs(a);
            try {
                std::smatch m;
                if (!std::regex_search(s, m, std::regex(pattern)))
                    return Value::list();
                std::vector<Value> groups;
                groups.push_back(Value::none());
                for (size_t i = 1; i < m.size(); ++i)
                    groups.push_back(m[i].matched ? Value::str(m[i].str()) : Value::none());
                return Value::list({
                    Value::integer(static_cast<int64_t>(m.position(0))),
                    Value::integer(static_cast<int64_t>(m.position(0) + m.length(0))),
                    Value::list(std::move(groups)),
                    Value::str(m.str(0))
                });
            } catch (const std::regex_error&) { panicHere("regexp: invalid pattern"); }
        });
    globals_->vars["__regex_replace"] = biFn({"pattern", "s", "to"},
        [regexArgs](std::vector<Value>& a) -> Value {
            if (a.size() < 3 || a[2].k != VK::Str)
                panicHere("regexp: expected replacement string");
            auto [pattern, s] = regexArgs(a);
            try { return Value::str(std::regex_replace(s, std::regex(pattern), a[2].s)); }
            catch (const std::regex_error&) { panicHere("regexp: invalid pattern"); }
        });
    globals_->vars["__regex_split"] = biFn({"pattern", "s"},
        [regexArgs](std::vector<Value>& a) -> Value {
            auto [pattern, s] = regexArgs(a);
            try {
                std::vector<Value> out;
                std::regex re(pattern);
                std::sregex_token_iterator it(s.begin(), s.end(), re, -1), end;
                for (; it != end; ++it) out.push_back(Value::str(*it));
                return Value::list(std::move(out));
            } catch (const std::regex_error&) { panicHere("regexp: invalid pattern"); }
        });

    // Phase-3 bigint surface ------------------------------------------------
    globals_->vars["BigInt"] = biFn({"s"}, [](std::vector<Value>& a) -> Value {
        bignum::Big b;
        if (a[0].k == VK::Int) {
            b = bignum::fromI64(a[0].i);
        } else if (a[0].k == VK::Str) {
            const std::string& text = a[0].s;
            size_t first = (text.empty() || (text[0] != '+' && text[0] != '-')) ? 0 : 1;
            if (first == text.size() ||
                !std::all_of(text.begin() + static_cast<std::ptrdiff_t>(first),
                             text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
                panicHere("big_int() expects a signed decimal string");
            b = bignum::fromStr(a[0].s);
            if (!b.valid) panicHere("big_int() expects a signed decimal string");
        } else if (a[0].k == VK::BigInt) {
            return a[0];
        } else {
            panicHere("big_int() expects an int or string");
        }
        Value v;
        v.k = VK::BigInt;
        v.neg = b.neg;
        v.limbs = std::make_shared<std::vector<uint64_t>>(std::move(b.limbs));
        return v;
    });
    globals_->vars["big_int"] = globals_->vars["BigInt"];
    globals_->vars["BitLength"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::BigInt) {
            if (!a[0].limbs) return Value::integer(0);
            return Value::integer(bignum::bitLength(*a[0].limbs));
        }
        // existing int path
        int64_t v = a[0].i;
        uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
        if (u == 0) return Value::integer(0);
        int n = 0; while (u) { n++; u >>= 1; }
        return Value::integer(n);
    });
    globals_->vars["BitCount"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::BigInt) {
            if (!a[0].limbs) return Value::integer(0);
            return Value::integer(bignum::bitCount(*a[0].limbs));
        }
        int64_t v = a[0].i;
        unsigned c = 0;
        uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
        while (u) { c += (u & 1); u >>= 1; }
        return Value::integer(c);
    });
    globals_->vars["bit_length"] = globals_->vars["BitLength"];
    globals_->vars["bit_count"] = globals_->vars["BitCount"];
    globals_->vars["IsPrime"] = biFn({"n"}, [](std::vector<Value>& a) -> Value {
        if (a[0].k == VK::Int) {
            int64_t n = a[0].i;
            if (n < 2) return Value::boolean(false);
            for (int64_t d = 2; d * d <= n; ++d)
                if (n % d == 0) return Value::boolean(false);
            return Value::boolean(true);
        }
        if (a[0].k == VK::BigInt) {
            bignum::Big b;
            b.neg = a[0].neg;
            if (a[0].limbs) b.limbs = *a[0].limbs;
            return Value::boolean(bignum::isPrime(b));
        }
        panicHere("is_prime: expected int or bigint");
    });
    globals_->vars["is_prime"] = globals_->vars["IsPrime"];
    auto nextRandom = [this]() -> uint64_t {
        uint64_t x = rngState_;
        x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
        rngState_ = x;
        return x * 2685821657736338717ULL;
    };
    globals_->vars["rand"] = biFn({}, [nextRandom](std::vector<Value>&) -> Value {
        // xorshift64* gives a cheap deterministic stream per interpreter;
        // callers needing cryptographic randomness use pat.secrets instead.
        uint64_t bits = nextRandom();
        return Value::floating((double)(bits >> 11) * (1.0 / 9007199254740992.0));
    });
    globals_->vars["seed"] = biFn({"n"}, [this](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int) panicHere("seed: expected an integer");
        rngState_ = static_cast<uint64_t>(a[0].i);
        if (rngState_ == 0) rngState_ = 0x9e3779b97f4a7c15ULL;
        return Value::none();
    });
    globals_->vars["rand_int"] = biFn({"lo", "hi"}, [this, nextRandom](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::Int || a[1].k != VK::Int)
            panicHere("rand_int: bounds must be integers");
        if (a[0].i >= a[1].i) panicHere("rand_int: expected lo < hi");
        __int128 span = static_cast<__int128>(a[1].i) - a[0].i;
        int64_t offset = static_cast<int64_t>(static_cast<__uint128_t>(nextRandom()) %
                                              static_cast<__uint128_t>(span));
        return Value::integer(a[0].i + offset);
    });
    globals_->vars["rand_float"] = biFn({"lo", "hi"}, [this, nextRandom](std::vector<Value>& a) -> Value {
        if ((a[0].k != VK::Int && a[0].k != VK::Float) ||
            (a[1].k != VK::Int && a[1].k != VK::Float))
            panicHere("rand_float: bounds must be numeric");
        double lo = a[0].k == VK::Int ? static_cast<double>(a[0].i) : a[0].d;
        double hi = a[1].k == VK::Int ? static_cast<double>(a[1].i) : a[1].d;
        if (!(lo < hi)) panicHere("rand_float: expected lo < hi");
        double unit = static_cast<double>(nextRandom() >> 11) /
                      9007199254740992.0;
        return Value::floating(lo + (hi - lo) * unit);
    });
    globals_->vars["shuffle"] = biFn({"xs"}, [this, nextRandom](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::List || !a[0].vec) panicHere("shuffle: expected a list");
        for (size_t i = a[0].vec->size(); i > 1; --i) {
            size_t j = static_cast<size_t>(nextRandom() % i);
            std::swap((*a[0].vec)[i - 1], (*a[0].vec)[j]);
        }
        return Value::none();
    });
    globals_->vars["choice"] = biFn({"xs"}, [this, nextRandom](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::List || !a[0].vec || a[0].vec->empty())
            panicHere("choice: expected a non-empty list");
        return (*a[0].vec)[static_cast<size_t>(nextRandom() % a[0].vec->size())];
    });
    globals_->vars["sample"] = biFn({"xs", "k"}, [this, nextRandom](std::vector<Value>& a) -> Value {
        if (a[0].k != VK::List || !a[0].vec || a[1].k != VK::Int || a[1].i < 0 ||
            static_cast<uint64_t>(a[1].i) > a[0].vec->size())
            panicHere("sample: invalid list or sample size");
        std::vector<Value> out = *a[0].vec;
        for (size_t i = out.size(); i > 1; --i)
            std::swap(out[i - 1], out[static_cast<size_t>(nextRandom() % i)]);
        out.resize(static_cast<size_t>(a[1].i));
        return Value::list(std::move(out));
    });
    auto intArg = [this](const Value& v, const char* name) -> int64_t {
        if (v.k != VK::Int) panicHere(std::string(name) + ": expected an integer");
        return v.i;
    };
    auto primeInt = [](int64_t n) {
        if (n < 2) return false;
        if (n % 2 == 0) return n == 2;
        for (int64_t d = 3; d <= n / d; d += 2)
            if (n % d == 0) return false;
        return true;
    };
    globals_->vars["next_prime"] = biFn({"n"}, [this, intArg, primeInt](std::vector<Value>& a) -> Value {
        int64_t n = intArg(a[0], "next_prime");
        if (n < 2) return Value::integer(2);
        if (n == INT64_MAX) panicHere("next_prime: integer overflow");
        for (int64_t p = n + 1;; ++p) {
            if (primeInt(p)) return Value::integer(p);
            if (p == INT64_MAX) panicHere("next_prime: integer overflow");
        }
    });
    globals_->vars["prime_factors"] = biFn({"n"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t n = intArg(a[0], "prime_factors");
        if (n <= 0) panicHere("prime_factors: expected a positive integer");
        std::vector<Value> out;
        for (int64_t d = 2; d <= n / d; ++d)
            while (n % d == 0) { out.push_back(Value::integer(d)); n /= d; }
        if (n > 1) out.push_back(Value::integer(n));
        return Value::list(std::move(out));
    });
    globals_->vars["phi"] = biFn({"n"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t n = intArg(a[0], "phi");
        if (n <= 0) panicHere("phi: expected a positive integer");
        int64_t result = n;
        for (int64_t p = 2; p <= n / p; ++p) if (n % p == 0) {
            result -= result / p;
            while (n % p == 0) n /= p;
        }
        if (n > 1) result -= result / n;
        return Value::integer(result);
    });
    globals_->vars["pow_mod"] = biFn({"base", "exp", "mod"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t base = intArg(a[0], "pow_mod"), exp = intArg(a[1], "pow_mod"), mod = intArg(a[2], "pow_mod");
        if (exp < 0 || mod <= 0) panicHere("pow_mod: expected exp >= 0 and mod > 0");
        int64_t result = 1 % mod; base %= mod;
        while (exp) {
            if (exp & 1) result = static_cast<int64_t>((static_cast<__int128>(result) * base) % mod);
            base = static_cast<int64_t>((static_cast<__int128>(base) * base) % mod);
            exp >>= 1;
        }
        return Value::integer(result < 0 ? result + mod : result);
    });
    globals_->vars["inv_mod"] = biFn({"a", "mod"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t x = intArg(a[0], "inv_mod"), mod = intArg(a[1], "inv_mod");
        if (mod <= 1) panicHere("inv_mod: modulus must be greater than one");
        int64_t oldR = x, r = mod, oldS = 1, s = 0;
        while (r) { int64_t q = oldR / r; std::tie(oldR, r) = std::make_tuple(r, oldR - q * r); std::tie(oldS, s) = std::make_tuple(s, oldS - q * s); }
        if (oldR != 1 && oldR != -1) panicHere("inv_mod: inverse does not exist");
        int64_t out = oldR < 0 ? -oldS : oldS;
        out %= mod; if (out < 0) out += mod;
        return Value::integer(out);
    });
    globals_->vars["binomial"] = biFn({"n", "k"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t n = intArg(a[0], "binomial"), k = intArg(a[1], "binomial");
        if (n < 0 || k < 0 || k > n) panicHere("binomial: expected 0 <= k <= n");
        k = std::min(k, n - k); __int128 out = 1;
        for (int64_t i = 1; i <= k; ++i) { out = out * (n - k + i) / i; if (out > INT64_MAX) panicHere("binomial: integer overflow"); }
        return Value::integer(static_cast<int64_t>(out));
    });
    globals_->vars["factorial"] = biFn({"n"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t n = intArg(a[0], "factorial"); if (n < 0) panicHere("factorial: expected a non-negative integer");
        __int128 out = 1; for (int64_t i = 2; i <= n; ++i) { out *= i; if (out > INT64_MAX) panicHere("factorial: integer overflow"); }
        return Value::integer(static_cast<int64_t>(out));
    });
    globals_->vars["isqrt"] = biFn({"n"}, [this, intArg](std::vector<Value>& a) -> Value {
        int64_t n = intArg(a[0], "isqrt"); if (n < 0) panicHere("isqrt: expected a non-negative integer");
        int64_t lo = 0, hi = std::min<int64_t>(n, 3037000499LL) + 1;
        while (lo + 1 < hi) { int64_t mid = lo + (hi - lo) / 2; if (mid <= n / mid) lo = mid; else hi = mid; }
        return Value::integer(lo);
    });
    globals_->vars["pi"] = Value::floating(3.141592653589793238462643383279502884);
    globals_->vars["e"] = Value::floating(2.718281828459045235360287471352662498);

    // SP-8 public CapCase aliases and lightweight reflection predicates. Keep
    // these as aliases to the same builtin values so dispatch remains a
    // constant-time table lookup and shadowing remains ordinary name binding.
    globals_->vars["Map"] = globals_->vars["map"];
    globals_->vars["Filter"] = globals_->vars["filter"];
    globals_->vars["Reduce"] = globals_->vars["reduce"];
    globals_->vars["Any"] = globals_->vars["any"];
    globals_->vars["All"] = globals_->vars["all"];
    globals_->vars["Sum"] = globals_->vars["sum"];
    globals_->vars["Enumerate"] = globals_->vars["enumerate"];
    globals_->vars["Zip"] = globals_->vars["zip"];
    globals_->vars["Reversed"] = globals_->vars["reversed"];
    globals_->vars["Sorted"] = globals_->vars["sorted"];
    globals_->vars["Flatten"] = globals_->vars["flatten"];
    globals_->vars["Take"] = globals_->vars["take"];
    globals_->vars["Skip"] = globals_->vars["skip"];
    globals_->vars["First"] = globals_->vars["first"];
    globals_->vars["Last"] = globals_->vars["last"];
    globals_->vars["Count"] = globals_->vars["count"];
    globals_->vars["Round"] = globals_->vars["round"];
    globals_->vars["Floor"] = globals_->vars["floor"];
    globals_->vars["Ceil"] = globals_->vars["ceil"];
    globals_->vars["Clamp"] = globals_->vars["clamp"];
    globals_->vars["IsEven"] = globals_->vars["is_even"];
    globals_->vars["IsOdd"] = globals_->vars["is_odd"];
    globals_->vars["IsPrime"] = globals_->vars["is_prime"];
    globals_->vars["Rand"] = globals_->vars["rand"];
    globals_->vars["Typeof"] = globals_->vars["typeof"];
    globals_->vars["type_name"] = globals_->vars["typeof"];
    globals_->vars["Input"] = globals_->vars["input"];
    globals_->vars["ReadFile"] = globals_->vars["read_file"];
    globals_->vars["Read_Lines"] = globals_->vars["read_lines"];
    globals_->vars["WriteFile"] = globals_->vars["write_file"];
    globals_->vars["Sleep"] = globals_->vars["sleep"];
    globals_->vars["Upper"] = globals_->vars["upper"];
    globals_->vars["Lower"] = globals_->vars["lower"];
    globals_->vars["Trim"] = globals_->vars["trim"];
    globals_->vars["strip"] = globals_->vars["trim"];
    globals_->vars["startswith"] = globals_->vars["starts_with"];
    globals_->vars["endswith"] = globals_->vars["ends_with"];
    globals_->vars["is_none"] = biFn({"x"}, [](std::vector<Value>& a) {
        return Value::boolean(a[0].k == VK::None);
    });
    globals_->vars["is_list"] = biFn({"x"}, [](std::vector<Value>& a) {
        return Value::boolean(a[0].k == VK::List);
    });
    globals_->vars["is_dict"] = biFn({"x"}, [](std::vector<Value>& a) {
        return Value::boolean(a[0].k == VK::Dict);
    });
    globals_->vars["repeat"] = biFn({"s", "n"}, [](std::vector<Value>& a) {
        if (a[1].k != VK::Int || a[1].i < 0)
            panicHere("repeat: count must be non-negative");
        std::string out;
        for (int64_t i = 0; i < a[1].i; ++i) out += toStr(a[0]);
        return Value::str(std::move(out));
    });
    globals_->vars["pad"] = biFn({"s", "width", "fill"}, [](std::vector<Value>& a) {
        std::string out = toStr(a[0]);
        if (a[1].k != VK::Int || a[1].i < 0)
            panicHere("pad: width must be non-negative");
        std::string fill = a.size() > 2 ? toStr(a[2]) : " ";
        if (fill.empty()) fill = " ";
        while ((int64_t)out.size() < a[1].i) out += fill;
        if ((int64_t)out.size() > a[1].i) out.resize((size_t)a[1].i);
        return Value::str(std::move(out));
    });
    globals_->vars["format"] = biFn({"template", "arg"}, [](std::vector<Value>& a) {
        std::string out = toStr(a[0]);
        size_t pos = 0;
        for (size_t i = 1; i < a.size(); ++i) {
            pos = out.find("{}", pos);
            if (pos == std::string::npos) break;
            std::string value = toStr(a[i]);
            out.replace(pos, 2, value);
            pos += value.size();
        }
        return Value::str(std::move(out));
    });
    globals_->vars["PowMod"] = biFn({"b", "e", "m"}, [](std::vector<Value>& a) -> Value {
        bignum::Big base = bignum::fromStr(toStr(a[0]));
        bignum::Big exp  = bignum::fromStr(toStr(a[1]));
        bignum::Big mod  = bignum::fromStr(toStr(a[2]));
        bignum::Big r = base.powmod(exp, mod);
        Value v; v.k = VK::BigInt; v.neg = r.neg;
        v.limbs = std::make_shared<std::vector<uint64_t>>(std::move(r.limbs));
        return v;
    });

    // Kirn-style: previously checker-only free builtins that the runtime did
    // not bind. Implemented here so free Trunc/Fract/IsNan/IsInfinite/IsFinite
    // and ToString work (they used to fail at runtime).
    globals_->vars["Trunc"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
        return Value::integer(checkedFloatToInt(std::trunc(d), "trunc"));
    });
    globals_->vars["Fract"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
        return Value::floating(d - std::trunc(d));
    });
    globals_->vars["IsNan"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
        return Value::boolean(std::isnan(d));
    });
    globals_->vars["IsInfinite"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
        return Value::boolean(std::isinf(d));
    });
    globals_->vars["IsFinite"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
        return Value::boolean(std::isfinite(d));
    });
    globals_->vars["ToString"] = biFn({"x"}, [](std::vector<Value>& a) -> Value {
        return Value::str(toStr(a[0]));
    });

    // Kirn-style dual-named free builtins: each CapCase name also binds the
    // __CapCase form (e.g. Rational / __Rational). The old snake_case forms
    // are gone.
    for (const char* n : {
             "Ord", "Chr", "BitLength", "BitCount",
             "Rational", "Numerator", "Denominator",
             "ToFloat", "ToInt", "ToRational", "FAbs",
             "Exp", "Log", "Log2", "Log10",
             "Sin", "Cos", "Tan", "Sinh", "Cosh", "Tanh",
             "Floor", "Ceil", "Round", "Trunc", "Fract",
             "IsNan", "IsInfinite", "IsFinite",
             "BigInt", "IsPrime", "PowMod", "ToBytes", "FromBytes",
             "HexDigits", "ToString",
             "RationalAdd", "RationalSub", "RationalMul", "RationalDiv",
             "RationalPow", "RationalEq", "RationalNe", "RationalLt",
             "RationalLe", "RationalGt", "RationalGe",
             "CopySign", "Pow"}) {
        auto it = globals_->vars.find(n);
        if (it != globals_->vars.end())
            globals_->vars[std::string("__") + n] = it->second;
    }

    // pseudo-modules are prebound; explicit imports rebind the same values
    for (const char* m :
         {"math", "time", "io", "mem", "json", "text", "os", "parallel",
          "error", "sync", "reflect", "net", "sys", "process", "socket", "crypto", "compress", "sqlite", "console", "keyboard"})
        globals_->vars[m] = Value::module(m);
}

Value Interpreter::resolveModulePath(const std::string& dotted) {
    if (dotted.rfind("c:", 0) == 0)
        return loadForeignModule("c", dotted.substr(2));
    // real module files win over native pseudo-module stubs
    Value real = loadModuleFile(dotted);
    if (real.k != VK::None) return real;

    auto parts = splitDots(dotted);
    Value cur = Value::module(parts[0]);
    std::string acc = parts[0];
    for (size_t i = 1; i < parts.size(); ++i) {
        Value nxt = moduleMember(acc, parts[i]);
        if (nxt.k != VK::Module) panicHere("'" + parts[i] + "' is not a module");
        acc += "." + parts[i];
        cur = nxt;
        cur.typeName = acc;
    }
    return cur;
}

// ---------------------------------------------------------------------------
// module loader: dotted/slash import paths -> <dir>/<path>.kn source files
// ---------------------------------------------------------------------------

static bool readFileIfExists(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// entry-file convention inside an installed package directory:
//   kirn.toml [package] main = "..."
//     -> pin.kn (package initializer / public-API aggregator)
//     -> mod.kn -> <dirname>.kn -> lone *.kn
static bool resolvePackageEntry(const std::string& dir, std::string& out) {
    std::string manifest;
    // Kirn has one canonical project manifest name. Do not silently probe or
    // describe a legacy spelling here: installed packages and source projects
    // both use kirn.toml.
    readFileIfExists(dir + "/kirn.toml", manifest);
    if (!manifest.empty()) {
        kirn::tomlmini::Doc doc = kirn::tomlmini::parse(manifest);
        std::string mainf = kirn::tomlmini::get(doc, "package", "main");
        std::string probe;
        if (!mainf.empty() &&
            readFileIfExists(dir + "/" + mainf, probe)) {
            out = dir + "/" + mainf;
            return true;
        }
    }
    const char* defaults[] = {"/pin.kn", "/code/pin.kn", "/mod.kn",
                              "/code/mod.kn"};
    for (const char* d : defaults) {
        std::string probe;
        if (readFileIfExists(dir + d, probe)) {
            out = dir + d;
            return true;
        }
    }
    // <dirname>.kn then a single top-level source file
    std::string base = dir;
    size_t cut = base.find_last_of("/\\");
    if (cut != std::string::npos) base = base.substr(cut + 1);
    std::string probe;
    std::vector<std::string> tops;
    if (readFileIfExists(dir + "/" + base + ".kn", probe))
        tops.push_back(dir + "/" + base + ".kn");
    if (tops.empty()) {
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, ec), end;
        if (!ec)
            for (; it != end; it.increment(ec))
                if (!ec && it->is_regular_file(ec) &&
                    it->path().extension() == ".kn")
                    tops.push_back(it->path().string());
    }
    if (tops.size() == 1) {
        out = tops[0];
        return true;
    }
    return false;
}

namespace {

std::string ffiShellQuote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

std::string ffiModuleRel(const std::string& module) {
    std::string rel;
    for (char c : module) rel += (c == '.' || c == '\\') ? '/' : c;
    return rel;
}

void ffiDependencyFingerprint(const fs::path& path, std::set<std::string>& seen,
                              std::string& out) {
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(path, ec);
    const std::string key = ec ? path.generic_string() : canonical.generic_string();
    if (!seen.insert(key).second) return;
    std::string text;
    if (!readFileIfExists(key, text)) return;
    out += "\n--dep " + key + "\n" + text;
    static const std::regex include(R"(^\s*#\s*include\s*[\"<]([^\">]+)[\">])",
                                    std::regex::ECMAScript | std::regex::multiline);
    for (auto it = std::sregex_iterator(text.begin(), text.end(), include);
         it != std::sregex_iterator(); ++it) {
        fs::path child = fs::path(key).parent_path() / (*it)[1].str();
        if (fs::is_regular_file(child)) ffiDependencyFingerprint(child, seen, out);
    }
}

std::string ffiCompilerStamp(const std::string& compiler, const std::string& versionCommand) {
    std::string stamp = compiler + versionCommand;
#ifndef _WIN32
    FILE* pipe = ::popen((ffiShellQuote(compiler) + versionCommand + " 2>/dev/null").c_str(), "r");
    if (!pipe) return stamp;
    char buffer[256] = {};
    if (std::fgets(buffer, sizeof(buffer), pipe)) stamp += std::string("\n") + buffer;
    ::pclose(pipe);
#endif
    return stamp;
}

static Value execProcess(const std::vector<std::string>& argv,
                         const std::string& input, int64_t timeoutSeconds);

struct PythonApi {
    using Obj = void*;
    ffi::DynamicLibrary library;
    std::mutex mutex;
    bool ready = false;
    void (*initialize)() = nullptr;
    int (*gilEnsure)() = nullptr;
    void (*gilRelease)(int) = nullptr;
    int (*runSimple)(const char*, void*) = nullptr;
    Obj (*mainModule)(const char*) = nullptr;
    Obj (*getAttr)(Obj, const char*) = nullptr;
    Obj (*tupleNew)(size_t) = nullptr;
    Obj (*longFrom)(long long) = nullptr;
    Obj (*unicodeFrom)(const char*) = nullptr;
    const char* (*unicodeAs)(Obj) = nullptr;
    int (*tupleSet)(Obj, size_t, Obj) = nullptr;
    Obj (*call)(Obj, Obj) = nullptr;
    long long (*longAs)(Obj) = nullptr;
    Obj (*errorOccurred)() = nullptr;
    void (*errorPrint)() = nullptr;
    void (*decRef)(Obj) = nullptr;
};

static PythonApi& pythonApi() {
    static PythonApi api;
    std::lock_guard<std::mutex> lock(api.mutex);
    if (api.ready) return api;
    std::string error;
    const char* configured = std::getenv("KIRN_PYTHON_LIB");
    std::vector<std::string> names;
    if (configured && *configured) names.emplace_back(configured);
#ifdef _WIN32
    names.insert(names.end(), {"python314.dll", "python313.dll", "python312.dll",
                               "python311.dll", "python310.dll"});
#elif defined(__APPLE__)
    names.insert(names.end(), {"libpython3.14.dylib", "libpython3.13.dylib",
                               "libpython3.12.dylib", "libpython3.dylib"});
#else
    names.insert(names.end(), {"libpython3.14.so", "libpython3.13.so",
                               "libpython3.12.so", "libpython3.so"});
#endif
    for (const auto& name : names)
        if (api.library.open(name, error)) break;
    if (!api.library.loaded()) panicHere("KIRN-FFI-E0501: Python embed library not found; set KIRN_PYTHON_LIB");
    auto load = [&](auto& slot, const char* name) {
        void* p = api.library.symbol(name, error);
        if (!p) panicHere("KIRN-FFI-E0502: Python API symbol '" + std::string(name) + "' is missing");
        slot = reinterpret_cast<std::decay_t<decltype(slot)>>(p);
    };
    load(api.initialize, "Py_Initialize");
    load(api.gilEnsure, "PyGILState_Ensure");
    load(api.gilRelease, "PyGILState_Release");
    load(api.runSimple, "PyRun_SimpleStringFlags");
    load(api.mainModule, "PyImport_AddModule");
    load(api.getAttr, "PyObject_GetAttrString");
    load(api.tupleNew, "PyTuple_New");
    load(api.longFrom, "PyLong_FromLongLong");
    load(api.unicodeFrom, "PyUnicode_FromString");
    load(api.unicodeAs, "PyUnicode_AsUTF8");
    load(api.tupleSet, "PyTuple_SetItem");
    load(api.call, "PyObject_CallObject");
    load(api.longAs, "PyLong_AsLongLong");
    load(api.errorOccurred, "PyErr_Occurred");
    load(api.errorPrint, "PyErr_Print");
    load(api.decRef, "Py_DecRef");
    api.initialize();
    api.ready = true;
    return api;
}

static std::string dedentForeignSource(const std::string& source) {
    std::string code = source;
    size_t common = std::string::npos;
    size_t lineStart = 0;
    while (lineStart < code.size()) {
        size_t lineEnd = code.find('\n', lineStart);
        if (lineEnd == std::string::npos) lineEnd = code.size();
        size_t spaces = lineStart;
        while (spaces < lineEnd && (code[spaces] == ' ' || code[spaces] == '\t')) ++spaces;
        if (spaces < lineEnd) common = common == std::string::npos
            ? spaces - lineStart : std::min(common, spaces - lineStart);
        if (lineEnd == code.size()) break;
        lineStart = lineEnd + 1;
    }
    if (common == std::string::npos || common == 0) return code;
    std::string dedented;
    lineStart = 0;
    while (lineStart < code.size()) {
        size_t lineEnd = code.find('\n', lineStart);
        bool last = lineEnd == std::string::npos;
        if (last) lineEnd = code.size();
        size_t remove = std::min(common, lineEnd - lineStart);
        dedented.append(code, lineStart + remove, lineEnd - lineStart - remove);
        if (!last) dedented.push_back('\n');
        if (last) break;
        lineStart = lineEnd + 1;
    }
    return dedented;
}

struct PythonCallPlan {
    PythonApi::Obj function = nullptr;
    ~PythonCallPlan() {
        if (!function) return;
        PythonApi& api = pythonApi();
        int state = api.gilEnsure();
        api.decRef(function);
        api.gilRelease(state);
    }
};

static std::shared_ptr<PythonCallPlan> pythonPrepare(const std::string& source,
                                                     const std::string& functionName) {
    PythonApi& api = pythonApi();
    std::lock_guard<std::mutex> lock(api.mutex);
    int state = api.gilEnsure();
    const std::string code = dedentForeignSource(source);
    if (api.runSimple(code.c_str(), nullptr) != 0) {
        api.errorPrint(); api.gilRelease(state);
        panicHere("KIRN-FFI-E0503: Python source evaluation failed");
    }
    PythonApi::Obj module = api.mainModule("__main__");
    PythonApi::Obj function = api.getAttr(module, functionName.c_str());
    if (!function) {
        api.errorPrint(); api.gilRelease(state);
        panicHere("KIRN-FFI-E0504: Python function '" + functionName + "' was not found");
    }
    api.gilRelease(state);
    auto plan = std::make_shared<PythonCallPlan>();
    plan->function = function;
    return plan;
}

static Value pythonInvokePrepared(const std::shared_ptr<PythonCallPlan>& plan,
                                  const std::vector<Value>& args, ffi::Kind retKind) {
    PythonApi& api = pythonApi();
    std::lock_guard<std::mutex> lock(api.mutex);
    int state = api.gilEnsure();
    PythonApi::Obj tuple = api.tupleNew(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        PythonApi::Obj item = args[i].k == VK::Str
            ? api.unicodeFrom(args[i].s.c_str())
            : api.longFrom(args[i].k == VK::Int ? args[i].i : 0);
        api.tupleSet(tuple, i, item);
    }
    PythonApi::Obj result = api.call(plan->function, tuple);
    if (!result || api.errorOccurred()) {
        api.errorPrint(); api.gilRelease(state);
        panicHere("KIRN-FFI-E0505: Python call failed");
    }
    if (retKind == ffi::Kind::CString) {
        const char* text = api.unicodeAs(result);
        std::string out = text ? text : "";
        api.decRef(result); api.decRef(tuple);
        api.gilRelease(state);
        return Value::str(std::move(out));
    }
    long long value = api.longAs(result);
    api.decRef(result); api.decRef(tuple);
    api.gilRelease(state);
    if (retKind == ffi::Kind::Void) return Value::none();
    if (retKind == ffi::Kind::Float) return Value::floating(static_cast<double>(value));
    return Value::integer(static_cast<int64_t>(value));
}

static Value pythonInvokePreparedBatch(const std::shared_ptr<PythonCallPlan>& plan,
                                       const std::vector<Value>& args,
                                       ffi::Kind retKind, int64_t iterations) {
    PythonApi& api = pythonApi();
    std::lock_guard<std::mutex> lock(api.mutex);
    int state = api.gilEnsure();
    PythonApi::Obj tuple = api.tupleNew(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        PythonApi::Obj item = args[i].k == VK::Str
            ? api.unicodeFrom(args[i].s.c_str())
            : api.longFrom(args[i].k == VK::Int ? args[i].i : 0);
        api.tupleSet(tuple, i, item);
    }
    PythonApi::Obj result = nullptr;
    for (int64_t i = 0; i < iterations; ++i) {
        if (result) api.decRef(result);
        result = api.call(plan->function, tuple);
        if (!result) {
            api.errorPrint();
            if (result) api.decRef(result);
            api.decRef(tuple);
            api.gilRelease(state);
            panicHere("KIRN-FFI-E0505: Python call failed");
        }
    }
    if (api.errorOccurred()) {
        api.errorPrint();
        if (result) api.decRef(result);
        api.decRef(tuple);
        api.gilRelease(state);
        panicHere("KIRN-FFI-E0505: Python call failed");
    }
    Value out;
    if (retKind == ffi::Kind::CString) {
        const char* text = api.unicodeAs(result);
        out = Value::str(text ? text : "");
    } else if (retKind == ffi::Kind::Void) {
        out = Value::none();
    } else if (retKind == ffi::Kind::Float) {
        out = Value::floating(static_cast<double>(api.longAs(result)));
    } else {
        out = Value::integer(static_cast<int64_t>(api.longAs(result)));
    }
    api.decRef(result);
    api.decRef(tuple);
    api.gilRelease(state);
    return out;
}

static Value pythonInvoke(const std::string& source, const std::string& functionName,
                          const std::vector<Value>& args, ffi::Kind retKind) {
    return pythonInvokePrepared(pythonPrepare(source, functionName), args, retKind);
}

// Ruby's public embedding API uses VALUE/ID handles and protects Ruby
// exceptions with rb_protect. Keep the ABI dynamic, like the Python bridge,
// so Kirn does not need to be linked to one particular CRuby release.
struct RubyApi {
    using RValue = uintptr_t;
    using RId = uintptr_t;
    ffi::DynamicLibrary library;
    std::mutex mutex;
    bool ready = false;
    void (*initStack)(void*) = nullptr;
    void (*initialize)() = nullptr;
    void (*initLoadpath)() = nullptr;
    RValue (*defineModule)(const char*) = nullptr;
    RValue (*evalProtect)(const char*, int*) = nullptr;
    RValue (*funcallv)(RValue, RId, int, const RValue*) = nullptr;
    RValue (*protect)(RValue (*)(RValue), RValue, int*) = nullptr;
    RId (*intern)(const char*) = nullptr;
    RValue (*ll2inum)(long long) = nullptr;
    long long (*num2ll)(RValue) = nullptr;
    RValue (*floatNew)(double) = nullptr;
    double (*num2dbl)(RValue) = nullptr;
    RValue (*strNewCstr)(const char*) = nullptr;
    char* (*stringValueCstr)(RValue*) = nullptr;
    RValue (*objAsString)(RValue) = nullptr;
    RValue (*errinfo)() = nullptr;
};

static RubyApi& rubyApi() {
    static RubyApi api;
    std::lock_guard<std::mutex> lock(api.mutex);
    if (api.ready) return api;
    std::string error;
    const char* configured = std::getenv("KIRN_RUBY_LIB");
    std::vector<std::string> names;
    if (configured && *configured) names.emplace_back(configured);
#ifdef _WIN32
    names.insert(names.end(), {"x64-msvcrt-ruby340.dll", "x64-msvcrt-ruby330.dll",
                               "ruby340.dll", "ruby330.dll"});
#elif defined(__APPLE__)
    names.insert(names.end(), {"libruby.3.4.dylib", "libruby.3.3.dylib",
                               "libruby.dylib"});
#else
    names.insert(names.end(), {"libruby.so", "libruby.so.3.4", "libruby.so.3.3",
                               "libruby.so.3.2", "libruby.dylib"});
#endif
    for (const auto& name : names)
        if (api.library.open(name, error)) break;
    if (!api.library.loaded())
        panicHere("KIRN-FFI-E0601: Ruby embedding library not found; set KIRN_RUBY_LIB");
    auto load = [&](auto& slot, const char* name) {
        void* p = api.library.symbol(name, error);
        if (!p) panicHere("KIRN-FFI-E0602: Ruby API symbol '" + std::string(name) + "' is missing");
        slot = reinterpret_cast<std::decay_t<decltype(slot)>>(p);
    };
    load(api.initStack, "ruby_init_stack");
    load(api.initialize, "ruby_init");
    load(api.initLoadpath, "ruby_init_loadpath");
    load(api.defineModule, "rb_define_module");
    load(api.evalProtect, "rb_eval_string_protect");
    load(api.funcallv, "rb_funcallv");
    load(api.protect, "rb_protect");
    load(api.intern, "rb_intern");
    load(api.ll2inum, "rb_ll2inum");
    load(api.num2ll, "rb_num2ll");
    load(api.floatNew, "rb_float_new");
    load(api.num2dbl, "rb_num2dbl");
    load(api.strNewCstr, "rb_str_new_cstr");
    load(api.stringValueCstr, "rb_string_value_cstr");
    load(api.objAsString, "rb_obj_as_string");
    load(api.errinfo, "rb_errinfo");
    int stackAnchor = 0;
    api.initStack(&stackAnchor);
    api.initialize();
    api.initLoadpath();
    api.ready = true;
    return api;
}

static std::string rubyError(RubyApi& api) {
    RubyApi::RValue value = api.errinfo();
    if (!value) return "unknown Ruby exception";
    value = api.objAsString(value);
    char* text = api.stringValueCstr(&value);
    return text ? text : "unknown Ruby exception";
}

static RubyApi::RValue rubyLoadSource(const std::string& source,
                                      const std::string& moduleName) {
    RubyApi& api = rubyApi();
    std::lock_guard<std::mutex> lock(api.mutex);
    api.defineModule(moduleName.c_str());
    std::string code = "module " + moduleName + "\nclass << self\n" + source +
                       "\nend\nend\n";
    int state = 0;
    api.evalProtect(code.c_str(), &state);
    if (state) panicHere("KIRN-FFI-E0603: Ruby source evaluation failed: " + rubyError(api));
    // Fetch the module through a harmless Ruby expression so the bridge does
    // not depend on the address of CRuby's rb_cObject global.
    RubyApi::RValue module = api.evalProtect(moduleName.c_str(), &state);
    if (state) panicHere("KIRN-FFI-E0604: Ruby module lookup failed: " + rubyError(api));
    return module;
}

struct RubyCallContext {
    RubyApi* api = nullptr;
    RubyApi::RValue receiver = 0;
    RubyApi::RId method = 0;
    const std::vector<RubyApi::RValue>* args = nullptr;
};

static thread_local RubyCallContext* rubyCallContext = nullptr;

static RubyApi::RValue rubyCallThunk(RubyApi::RValue) {
    RubyCallContext& call = *rubyCallContext;
    return call.api->funcallv(call.receiver, call.method,
                              static_cast<int>(call.args->size()),
                              call.args->data());
}

struct RubyBatchContext {
    RubyApi* api = nullptr;
    RubyApi::RValue receiver = 0;
    RubyApi::RId method = 0;
    const std::vector<RubyApi::RValue>* args = nullptr;
    int64_t iterations = 0;
    RubyApi::RValue result = 0;
};

static thread_local RubyBatchContext* rubyBatchContext = nullptr;

static RubyApi::RValue rubyBatchThunk(RubyApi::RValue) {
    RubyBatchContext& call = *rubyBatchContext;
    for (int64_t i = 0; i < call.iterations; ++i)
        call.result = call.api->funcallv(call.receiver, call.method,
                                         static_cast<int>(call.args->size()),
                                         call.args->data());
    return call.result;
}

static Value rubyInvoke(RubyApi::RValue receiver, const std::string& functionName,
                        const std::vector<Value>& args, ffi::Kind retKind) {
    RubyApi& api = rubyApi();
    std::lock_guard<std::mutex> lock(api.mutex);
    std::vector<RubyApi::RValue> rubyArgs;
    rubyArgs.reserve(args.size());
    for (const auto& arg : args) {
        if (arg.k == VK::Str) rubyArgs.push_back(api.strNewCstr(arg.s.c_str()));
        else if (arg.k == VK::Float) rubyArgs.push_back(api.floatNew(arg.d));
        else rubyArgs.push_back(api.ll2inum(arg.k == VK::Int ? arg.i : 0));
    }
    RubyCallContext context{&api, receiver, api.intern(functionName.c_str()), &rubyArgs};
    rubyCallContext = &context;
    int state = 0;
    RubyApi::RValue result = api.protect(rubyCallThunk, 0, &state);
    rubyCallContext = nullptr;
    if (state) panicHere("KIRN-FFI-E0605: Ruby call '" + functionName + "' failed: " + rubyError(api));
    if (retKind == ffi::Kind::Void) return Value::none();
    if (retKind == ffi::Kind::CString) {
        RubyApi::RValue textValue = api.objAsString(result);
        char* text = api.stringValueCstr(&textValue);
        return Value::str(text ? text : "");
    }
    if (retKind == ffi::Kind::Float) return Value::floating(api.num2dbl(result));
    return Value::integer(static_cast<int64_t>(api.num2ll(result)));
}

static Value rubyInvokeBatch(RubyApi::RValue receiver, const std::string& functionName,
                             const std::vector<Value>& args, ffi::Kind retKind,
                             int64_t iterations) {
    RubyApi& api = rubyApi();
    std::lock_guard<std::mutex> lock(api.mutex);
    std::vector<RubyApi::RValue> rubyArgs;
    rubyArgs.reserve(args.size());
    for (const auto& arg : args) {
        if (arg.k == VK::Str) rubyArgs.push_back(api.strNewCstr(arg.s.c_str()));
        else if (arg.k == VK::Float) rubyArgs.push_back(api.floatNew(arg.d));
        else rubyArgs.push_back(api.ll2inum(arg.k == VK::Int ? arg.i : 0));
    }
    RubyBatchContext context{&api, receiver, api.intern(functionName.c_str()),
                             &rubyArgs, iterations, 0};
    rubyBatchContext = &context;
    int state = 0;
    RubyApi::RValue result = api.protect(rubyBatchThunk, 0, &state);
    rubyBatchContext = nullptr;
    if (state) panicHere("KIRN-FFI-E0605: Ruby call '" + functionName + "' failed: " + rubyError(api));
    if (retKind == ffi::Kind::Void) return Value::none();
    if (retKind == ffi::Kind::CString) {
        RubyApi::RValue textValue = api.objAsString(result);
        char* text = api.stringValueCstr(&textValue);
        return Value::str(text ? text : "");
    }
    if (retKind == ffi::Kind::Float) return Value::floating(api.num2dbl(result));
    return Value::integer(static_cast<int64_t>(api.num2ll(result)));
}

} // namespace

Value Interpreter::loadForeignModule(const std::string& language,
                                     const std::string& module) {
    if (language != "c" && language != "cpp" && language != "rust" && language != "go" &&
        language != "python" && language != "ruby")
        panicHere("KIRN-FFI-E0001: unsupported foreign language '" + language + "'");
    const std::string key = language + ":" + module;
    {
        std::lock_guard<std::mutex> lock(ffiLoadM_);
        auto loaded = loadedModules_.find(key);
        if (loaded != loadedModules_.end()) {
            Value m = Value::module(key);
            m.typeName = "__loaded__:" + key;
            return m;
        }
    }

    std::string rel = ffiModuleRel(module);
    std::string sourcePath;
    std::string libraryPath;
    auto embedded = ffiEmbeddedPaths_.find(key);
    if (embedded != ffiEmbeddedPaths_.end()) sourcePath = embedded->second;
    auto bundledForeign = embeddedSources_.find("@ffi/" + language + "/" + rel);
    if (sourcePath.empty() && bundledForeign != embeddedSources_.end()) {
        fs::path dir = fs::temp_directory_path() / "kirn-ffi" / "bundled";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const auto hash = std::hash<std::string>{}(language + "\n" + rel + "\n" + bundledForeign->second);
        fs::path source = dir / (std::string("kirn-") + std::to_string(hash) +
                                 (language == "cpp" ? ".cpp" : language == "rust" ? ".rs" :
                                  language == "go" ? ".go" : language == "python" ? ".py" :
                                  language == "ruby" ? ".rb" : ".c"));
        if (!fs::is_regular_file(source)) {
            std::ofstream out(source, std::ios::binary | std::ios::trunc);
            out << bundledForeign->second;
        }
        sourcePath = source.string();
    }
    for (const auto& dir : stdlibDirs_) {
        fs::path base = fs::path(dir) / rel;
        fs::path c = base;
        c += (language == "cpp" ? ".cpp" : language == "rust" ? ".rs" :
              language == "go" ? ".go" : language == "python" ? ".py" :
              language == "ruby" ? ".rb" : ".c");
        if (sourcePath.empty() && fs::is_regular_file(c)) sourcePath = c.string();
        for (const auto& candidate : {
#ifdef _WIN32
                 base.string() + ".dll",
#else
                 (base.parent_path() / ("lib" + base.filename().string() + ".so")).string(),
                 (base.parent_path() / ("lib" + base.filename().string() + ".dylib")).string(),
#endif
                 base.string() + ".so"}) {
            if (libraryPath.empty() && fs::is_regular_file(candidate)) libraryPath = candidate;
        }
    }
    if (sourcePath.empty() && libraryPath.empty())
        panicHere("KIRN-FFI-E0003: C module '" + module + "' was not found");

    // Parse the sidecar before producing any foreign artifact.  This is
    // important for Go: an explicit subprocess declaration must never cause a
    // c-shared Go runtime to be built or loaded into the Kirn process.
    std::vector<ast::StmtP> declarations;
    auto bundledSidecar = embeddedSources_.find(rel);
    if (bundledSidecar != embeddedSources_.end()) {
        DiagEngine diags;
        auto toks = Lexer(bundledSidecar->second, rel + ".kn", diags).lexAll();
        if (diags.errorCount() == 0) declarations = Parser(toks, diags).parseProgram();
        if (diags.errorCount() != 0)
            panicHere("KIRN-FFI-E0006: ABI declaration '" + rel + ".kn' is invalid");
    }
    for (const auto& dir : stdlibDirs_) {
        if (!declarations.empty()) break;
        fs::path sidecar = fs::path(dir) / rel;
        sidecar += ".kn";
        std::string text;
        if (!fs::is_regular_file(sidecar) || !readFileIfExists(sidecar.string(), text)) continue;
        DiagEngine diags;
        auto toks = Lexer(text, sidecar.string(), diags).lexAll();
        if (diags.errorCount() == 0) declarations = Parser(toks, diags).parseProgram();
        if (diags.errorCount() != 0)
            panicHere("KIRN-FFI-E0006: ABI declaration '" + sidecar.string() + "' is invalid");
        break;
    }

    bool subprocessDeclared = false;
    for (const auto& decl : declarations) {
        for (const auto& decorator : decl->decorators) {
            if (!decorator.bracket || decorator.name != "subprocess" || decorator.args.empty() ||
                !decorator.args[0].value) continue;
            const auto& value = *decorator.args[0].value;
            if ((value.kind == ast::ExKind::Ident || value.kind == ast::ExKind::Str) &&
                value.text == language) {
                subprocessDeclared = true;
                break;
            }
        }
        if (subprocessDeclared) break;
    }

    // Go's subprocess adapter still has a compile step, but must not fall
    // through to the native shared-library loader while sandboxed.
    if (language == "go" && ffi::sandboxEnabled() && !subprocessDeclared)
            panicHere("KIRN-FFI-E0800: embedded go is disabled by --ffi-sandbox; "
                      "mark declarations @[subprocess(go)] or disable sandbox mode");

    if (libraryPath.empty() && language != "python" && language != "ruby" && !subprocessDeclared) {
        const char* configured = std::getenv(language == "go" ? "KIRN_GO" : language == "rust" ? "KIRN_RUSTC" :
                                             language == "cpp" ? "KIRN_CXX" : "KIRN_CC");
#ifdef _WIN32
        std::string cc = configured ? configured : (language == "go" ? "go" : language == "rust" ? "rustc" :
                                                     language == "cpp" ? "c++" : "cc");
        std::string suffix = ".dll";
#else
        std::string cc = configured ? configured : (language == "go" ? "go" : language == "rust" ? "rustc" :
                                                     language == "cpp" ? "c++" : "cc");
#ifdef __APPLE__
        std::string suffix = ".dylib";
#else
        std::string suffix = ".so";
#endif
#endif
        std::set<std::string> dependencyPaths;
        std::string sourceContents;
        ffiDependencyFingerprint(sourcePath, dependencyPaths, sourceContents);
        const std::string targetTriple =
#ifdef _WIN32
            "windows";
#elif defined(__APPLE__)
            "darwin";
#else
            "unix";
#endif
        const std::string versionCommand = language == "go" ? " version" : " --version";
        const std::string compilerStamp = ffiCompilerStamp(cc, versionCommand);
        auto hash = std::hash<std::string>{}(language + "\n" + compilerStamp + "\n" +
                                             rel + "\n" + sourceContents + "\n" +
                                             targetTriple);
        fs::path outDir = fs::current_path() / ".kirn-ffi-cache" / language /
                          std::to_string(hash);
        std::error_code ec;
        fs::create_directories(outDir, ec);
        fs::path out = outDir / (
#ifdef _WIN32
            fs::path(rel).filename().string() + suffix
#else
            "lib" + fs::path(rel).filename().string() + suffix
#endif
        );
        fs::path dep = out;
        dep += ".d";
        bool cacheValid = fs::is_regular_file(out);
        if (cacheValid) {
            std::ifstream dependency(dep, std::ios::binary);
            std::string storedPath;
            size_t storedHash = 0;
            dependency >> std::quoted(storedPath) >> storedHash;
            cacheValid = dependency.good() && storedPath == sourcePath && storedHash == hash;
        }
        if (!cacheValid) {
            std::error_code removeError;
            fs::remove(out, removeError);
            if (std::system((ffiShellQuote(cc) + versionCommand + " >" +
#ifdef _WIN32
                            "NUL"
#else
                            "/dev/null"
#endif
                            " 2>&1").c_str()) != 0)
                panicHere("KIRN-FFI-E0002: foreign compiler '" + cc +
                          "' was not found; set the language toolchain environment variable");
            std::string command = language == "go"
                ? "GO111MODULE=off " + ffiShellQuote(cc) + " build -buildmode=c-shared -o " +
                  ffiShellQuote(out.string()) + " " + ffiShellQuote(sourcePath)
                : language == "rust"
                ? ffiShellQuote(cc) + " --crate-type cdylib -O -o " +
                  ffiShellQuote(out.string()) + " " + ffiShellQuote(sourcePath)
                : ffiShellQuote(cc) + " -shared -O2 ";
#ifndef _WIN32
            if (language != "rust" && language != "go") command += "-fPIC ";
#endif
            if (language != "rust" && language != "go")
                command += "-o " + ffiShellQuote(out.string()) + " " + ffiShellQuote(sourcePath);
            if (std::system(command.c_str()) != 0)
                panicHere("KIRN-FFI-E0004: foreign compiler failed for module '" + module +
                          "' (set " + std::string(language == "go" ? "KIRN_GO" : language == "rust" ? "KIRN_RUSTC" :
                                                     language == "cpp" ? "KIRN_CXX" : "KIRN_CC") +
                          " to select a compiler)");
            std::ofstream dependency(dep, std::ios::binary | std::ios::trunc);
            dependency << std::quoted(sourcePath) << "\n" << hash << "\n";
        }
        libraryPath = out.string();
    }

    auto ffi = std::make_shared<ffi::FfiModule>();
    ffi->name = key;
    ffi->source = sourcePath;
    std::string error;
    if (language != "python" && language != "ruby" && !subprocessDeclared) {
        if (!ffi::checkNativeLoad(libraryPath, error))
            panicHere("KIRN-FFI-E0801: " + error);
        if (!ffi->library.open(libraryPath, error))
            panicHere("KIRN-FFI-E0005: cannot load '" + libraryPath + "': " + error);
    }

    if (ffi::sandboxEnabled() && (language == "python" || language == "ruby")) {
        bool unsafeEmbed = false;
        for (const auto& decl : declarations) {
            if (decl->kind != ast::StKind::FuncDef || !decl->externDef) continue;
            bool subprocess = false;
            bool embed = false;
            for (const auto& decorator : decl->decorators) {
                if (decorator.bracket && decorator.name == "subprocess") {
                    subprocess = true;
                }
                if (decorator.bracket && decorator.name == "embed") embed = true;
            }
            if (!subprocess || embed) unsafeEmbed = true;
        }
        if (unsafeEmbed)
            panicHere("KIRN-FFI-E0800: embedded " + language +
                      " is disabled by --ffi-sandbox; mark declarations @[subprocess(" +
                      language + ")] or disable sandbox mode");
    }

    auto applyPackedLayouts = [&](ffi::Signature& signature, const ast::Stmt& decl) {
        signature.packedArgs.resize(signature.args.size());
        for (size_t i = 0; i < decl.params.size(); ++i) {
            const auto& type = decl.params[i].type;
            if (!type || type->kind != ast::TyKind::Name) continue;
            auto si = structs_.find(type->name);
            if (si == structs_.end()) continue;
            bool packed = false;
            size_t requestedAlignment = 8;
            for (const auto& d : si->second->decorators)
                if (d.bracket && d.name == "packed") packed = true;
            for (const auto& d : si->second->decorators) {
                if (!d.bracket || d.name != "align" || d.args.empty() || !d.args[0].value)
                    continue;
                const auto& value = *d.args[0].value;
                if (value.kind != ast::ExKind::Int)
                    panicHere("KIRN-FFI-E0804: @[align] requires an integer byte alignment");
                requestedAlignment = static_cast<size_t>(std::stoull(value.text));
                if (requestedAlignment == 0 || (requestedAlignment & (requestedAlignment - 1)) != 0 ||
                    requestedAlignment > 8)
                    panicHere("KIRN-FFI-E0805: @[align] must be a power of two no greater than 8 for the scalar C ABI");
            }
            if (!packed) continue;
            auto layout = std::make_shared<ffi::PackedLayout>();
            for (const auto& field : si->second->fields) {
                ffi::Kind kind = ffi::kindForType(field.type);
                if (kind != ffi::Kind::Int && kind != ffi::Kind::Bool &&
                    kind != ffi::Kind::Char)
                    panicHere("KIRN-FFI-E0802: @[packed] struct '" + type->name +
                              "' only supports Int, Bool, and Char fields");
                layout->fields.push_back(kind);
            }
            layout->size = layout->fields.size() * sizeof(int64_t);
            layout->alignment = requestedAlignment;
            if (layout->size != 8 && layout->size != 16)
                panicHere("KIRN-FFI-E0803: @[packed] struct '" + type->name +
                          "' must contain one or two scalar fields");
            signature.args[i] = ffi::Kind::PackedStruct;
            signature.packedArgs[i] = std::move(layout);
        }
    };

    std::string rubySource;
    RubyApi::RValue rubyReceiver = 0;
    if (language == "ruby" && !sourcePath.empty()) {
        readFileIfExists(sourcePath, rubySource);
        const auto rubyHash = std::hash<std::string>{}(sourcePath + "\n" + rubySource);
        rubyReceiver = rubyLoadSource(rubySource, "KirnForeign_" + std::to_string(rubyHash));
    }

    if (language == "python" && declarations.empty() && !sourcePath.empty()) {
        std::string pythonSource;
        readFileIfExists(sourcePath, pythonSource);
        const std::regex definition(R"(\bdef\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\))");
        for (auto it = std::sregex_iterator(pythonSource.begin(), pythonSource.end(), definition);
             it != std::sregex_iterator(); ++it) {
            const std::smatch& match = *it;
            const std::string name = match[1].str();
            ffi::FfiFuncShim shim;
            shim.name = name;
            shim.signature.ret = ffi::Kind::Int;
            std::string params = match[2].str();
            if (!params.empty()) {
                shim.signature.args.resize(1, ffi::Kind::Int);
                for (char c : params) if (c == ',') shim.signature.args.push_back(ffi::Kind::Int);
            }
            shim.callback = [pythonSource, name, signature = shim.signature]
                            (std::vector<Value>& args) -> Value {
                return pythonInvoke(pythonSource, name, args, signature.ret);
            };
            ffi->functions[name] = std::move(shim);
        }
    }
    if (language == "ruby" && declarations.empty() && !sourcePath.empty()) {
        const std::regex definition(R"(^[ \t]*def[ \t]+([A-Za-z_][A-Za-z0-9_!?=]*)[ \t]*(?:\(([^)]*)\))?)",
                                    std::regex::multiline);
        for (auto it = std::sregex_iterator(rubySource.begin(), rubySource.end(), definition);
             it != std::sregex_iterator(); ++it) {
            const std::smatch& match = *it;
            const std::string name = match[1].str();
            ffi::FfiFuncShim shim;
            shim.name = name;
            shim.signature.ret = ffi::Kind::Int;
            const std::string params = match[2].str();
            if (!params.empty()) {
                shim.signature.args.resize(1, ffi::Kind::Int);
                for (char c : params) if (c == ',') shim.signature.args.push_back(ffi::Kind::Int);
            }
            shim.callback = [rubyReceiver, name, signature = shim.signature]
                            (std::vector<Value>& args) -> Value {
                return rubyInvoke(rubyReceiver, name, args, signature.ret);
            };
            ffi->functions[name] = std::move(shim);
        }
    }

    for (const auto& decl : declarations) {
        if (decl->kind != ast::StKind::FuncDef || !decl->externDef) continue;
        bool subprocess = false;
        std::string subprocessLanguage;
        bool embedPython = false;
        std::string embedLanguage;
        for (const auto& decorator : decl->decorators) {
            if (decorator.name == "subprocess") {
                subprocess = true;
                if (!decorator.args.empty() && decorator.args[0].value) {
                    const auto& value = *decorator.args[0].value;
                    if (value.kind == ast::ExKind::Ident || value.kind == ast::ExKind::Str)
                        subprocessLanguage = value.text;
                }
            } else if (decorator.name == "embed") {
                embedPython = true;
                if (!decorator.args.empty() && decorator.args[0].value) {
                    const auto& value = *decorator.args[0].value;
                    if (value.kind == ast::ExKind::Ident || value.kind == ast::ExKind::Str)
                        embedLanguage = value.text;
                }
            }
        }
        if (embedPython && !embedLanguage.empty() && embedLanguage != language)
            panicHere("KIRN-FFI-E0500: embed language '" + embedLanguage +
                      "' does not match foreign module language '" + language + "'");
        if (subprocess && !subprocessLanguage.empty() && subprocessLanguage != language)
            panicHere("KIRN-FFI-E0400: subprocess language '" + subprocessLanguage +
                      "' does not match foreign module language '" + language + "'");
        if (subprocess && language != "go" && language != "python" && language != "ruby")
            panicHere("KIRN-FFI-E0403: subprocess mode for '" + language +
                      "' requires a Go/Python/Ruby stdio adapter; use the compiled C-ABI mode or add an adapter");
        if (embedPython && (language == "python" || language == "ruby") && !sourcePath.empty()) {
            ffi::FfiFuncShim shim;
            shim.name = decl->name;
            shim.signature = ffi::signatureFor(*decl);
            const std::string functionName = decl->name;
            if (language == "ruby") {
                shim.callback = [rubyReceiver, functionName, signature = shim.signature]
                                (std::vector<Value>& args) -> Value {
                    return rubyInvoke(rubyReceiver, functionName, args, signature.ret);
                };
                shim.batch = [rubyReceiver, functionName, signature = shim.signature]
                             (const std::vector<Value>& args, int64_t iterations) -> Value {
                    return rubyInvokeBatch(rubyReceiver, functionName, args,
                                           signature.ret, iterations);
                };
            } else {
                const std::string source = [&] { std::string text; readFileIfExists(sourcePath, text); return text; }();
                auto plan = pythonPrepare(source, functionName);
                shim.callback = [plan, signature = shim.signature]
                            (std::vector<Value>& args) -> Value {
                    return pythonInvokePrepared(plan, args, signature.ret);
                };
                shim.batch = [plan, signature = shim.signature]
                             (const std::vector<Value>& args, int64_t iterations) -> Value {
                    return pythonInvokePreparedBatch(plan, args, signature.ret, iterations);
                };
            }
            ffi->functions[shim.name] = std::move(shim);
            continue;
        }
        if (subprocess && (language == "go" || language == "python" || language == "ruby") && !sourcePath.empty()) {
            std::string subprocessSource;
            readFileIfExists(sourcePath, subprocessSource);
            auto hash = std::hash<std::string>{}(sourcePath + "\n" + subprocessSource + ":subprocess");
            fs::path exe = fs::temp_directory_path() / "kirn-ffi" /
                           ((language == "go" ? std::string("go-proc-") :
                             std::string("python-proc-")) + std::to_string(hash));
#ifdef _WIN32
            exe += ".exe";
#endif
            if (language == "go" && !fs::is_regular_file(exe)) {
                const char* configured = std::getenv("KIRN_GO");
                std::string go = configured ? configured : "go";
                std::string command = "GO111MODULE=off " + ffiShellQuote(go) +
                    " build -o " + ffiShellQuote(exe.string()) + " " +
                    ffiShellQuote(sourcePath);
                if (std::system(command.c_str()) != 0)
                    panicHere("KIRN-FFI-E0401: Go subprocess build failed for '" + module + "'");
            }
            const std::string functionName = decl->name;
            const std::string interpreter = language == "python"
                ? (std::getenv("KIRN_PYTHON") ? std::getenv("KIRN_PYTHON") : "python3")
                : language == "ruby"
                ? (std::getenv("KIRN_RUBY") ? std::getenv("KIRN_RUBY") : "ruby") : "";
            ffi::FfiFuncShim shim;
            shim.name = decl->name;
            shim.signature = ffi::signatureFor(*decl);
            shim.callback = [exe, interpreter, language, sourcePath, functionName,
                             shimSignature = shim.signature]
                            (std::vector<Value>& args) -> Value {
                std::vector<std::string> argv;
                if (language == "python") {
                    argv = {interpreter, sourcePath, functionName};
                } else if (language == "ruby") {
                    argv = {interpreter, "-e",
                            "load ARGV.shift; n=ARGV.shift; a=ARGV.map { |x| x.match?(/\\A-?\\d+\\z/) ? x.to_i : x }; v=TOPLEVEL_BINDING.eval('self').send(n, *a); puts v unless v.nil?",
                            sourcePath, functionName};
                } else {
                    argv = {exe.string(), functionName};
                }
                for (const auto& arg : args) argv.push_back(toStr(arg));
                Value result = execProcess(argv, "", 30);
                const Value* code = dictField(result, "code");
                if (!code || code->i != 0) {
                    const Value* err = dictField(result, "stderr");
                    panicHere("KIRN-FFI-E0402: " + language + " subprocess failed: " +
                              (err ? toStr(*err) : "unknown error"));
                }
                const Value* output = dictField(result, "stdout");
                std::string text = output ? toStr(*output) : "";
                while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
                if (shimSignature.ret == ffi::Kind::Void) return Value::none();
                if (shimSignature.ret == ffi::Kind::Float) return Value::floating(std::stod(text));
                if (shimSignature.ret == ffi::Kind::CString) return Value::str(std::move(text));
                return Value::integer(std::stoll(text));
            };
            ffi->functions[shim.name] = std::move(shim);
            continue;
        }
        void* address = ffi->library.symbol(decl->name, error);
        if (!address)
            panicHere("KIRN-FFI-E0007: symbol '" + decl->name + "' was not found in '" +
                      libraryPath + "'" + (language == "cpp" ?
                      "; export it with extern \"C\" (or KIRN_EXPORT)" : language == "rust" ?
                      "; export it with #[no_mangle] pub extern \"C\" fn" : ""));
        ffi::FfiFuncShim shim;
        shim.name = decl->name;
        shim.address = address;
        shim.handles = &ffiHandles_;
        shim.signature = ffi::signatureFor(*decl);
        applyPackedLayouts(shim.signature, *decl);
        ffi->functions[shim.name] = std::move(shim);
    }
    // Convenience fallback: discover the ordinary C definitions used by the
    // Phase 1 contract. Explicit sidecar declarations remain authoritative;
    // discovery only covers scalar, pointer, and string signatures.
    if (!sourcePath.empty()) {
        std::string ctext;
        if (readFileIfExists(sourcePath, ctext)) {
            const auto discovered = ffi::discoverSymbols(language, ctext);
            for (const auto& decl : declarations) {
                if (decl->kind != ast::StKind::FuncDef || !decl->externDef) continue;
                auto found = std::find_if(discovered.begin(), discovered.end(),
                                          [&](const ffi::DiscoveredSymbol& symbol) {
                                              return symbol.name == decl->name;
                                          });
                if (found == discovered.end()) continue;
                const ffi::Signature declared = ffi::signatureFor(*decl);
                if (found->argsKnown && declared.args.size() != found->signature.args.size())
                    panicHere("KIRN-FFI-E0701: signature mismatch for '" + decl->name +
                              "' in " + language + " (declared " +
                              std::to_string(declared.args.size()) + " args, discovered " +
                              std::to_string(found->signature.args.size()) + ")");
                if (found->argsKnown && found->argTypesKnown) {
                    for (size_t i = 0; i < declared.args.size(); ++i)
                        if (declared.args[i] != found->signature.args[i])
                            panicHere("KIRN-FFI-E0702: argument " + std::to_string(i + 1) +
                                      " of '" + decl->name + "' does not match discovered " +
                                      language + " signature");
                }
                if (found->returnKnown && declared.ret != found->signature.ret)
                    panicHere("KIRN-FFI-E0703: return type of '" + decl->name +
                              "' does not match discovered " + language + " signature");
            }
            if (language == "rust") {
                const std::regex rustDefinition(
                    R"(\#\s*\[\s*no_mangle\s*\][\s\S]*?pub\s+extern\s+"C"\s+fn\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*(?:->\s*([^\s\{]+))?)");
                for (auto it = std::sregex_iterator(ctext.begin(), ctext.end(), rustDefinition);
                     it != std::sregex_iterator(); ++it) {
                    const std::smatch& match = *it;
                    const std::string name = match[1].str();
                    if (ffi->functions.count(name)) continue;
                    void* address = ffi->library.symbol(name, error);
                    if (!address) continue;
                    ffi::FfiFuncShim shim;
                    shim.name = name;
                    shim.address = address;
                    shim.handles = &ffiHandles_;
                    shim.signature.ret = match[3].str() == "()" ? ffi::Kind::Void : ffi::Kind::Int;
                    std::string argsText = match[2].str();
                    if (!argsText.empty()) {
                        size_t start = 0;
                        while (start <= argsText.size()) {
                            size_t comma = argsText.find(',', start);
                            shim.signature.args.push_back(ffi::Kind::Int);
                            if (comma == std::string::npos) break;
                            start = comma + 1;
                        }
                    }
                    ffi->functions[name] = std::move(shim);
                }
            }
            if (language == "go") {
                const std::regex goDefinition(
                    R"(//\s*export\s+([A-Za-z_][A-Za-z0-9_]*)[\s\S]*?func\s+\1\s*\(([^)]*)\)\s*([^\s\{]+)?)");
                for (auto it = std::sregex_iterator(ctext.begin(), ctext.end(), goDefinition);
                     it != std::sregex_iterator(); ++it) {
                    const std::smatch& match = *it;
                    const std::string name = match[1].str();
                    if (ffi->functions.count(name)) continue;
                    void* address = ffi->library.symbol(name, error);
                    if (!address) continue;
                    ffi::FfiFuncShim shim;
                    shim.name = name;
                    shim.address = address;
                    shim.handles = &ffiHandles_;
                    shim.signature.ret = match[3].str().empty() ? ffi::Kind::Void : ffi::Kind::Int;
                    std::string argsText = match[2].str();
                    if (!argsText.empty()) {
                        size_t start = 0;
                        while (start <= argsText.size()) {
                            size_t comma = argsText.find(',', start);
                            shim.signature.args.push_back(ffi::Kind::Int);
                            if (comma == std::string::npos) break;
                            start = comma + 1;
                        }
                    }
                    ffi->functions[name] = std::move(shim);
                }
            }
            const std::regex definition(
                R"((int64_t|uint64_t|int32_t|uint32_t|long|int|float|double|const[ \t]+char[ \t]*\*)[ \t]+([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(([^)]*)\)[ \t]*\{)");
            auto cKind = [](std::string text) {
                if (text.find("void") != std::string::npos) return ffi::Kind::Void;
                if (text.find("float") != std::string::npos ||
                    text.find("double") != std::string::npos) return ffi::Kind::Float;
                if (text.find("char") != std::string::npos && text.find('*') != std::string::npos)
                    return ffi::Kind::CString;
                return ffi::Kind::Int;
            };
            for (auto it = std::sregex_iterator(ctext.begin(), ctext.end(), definition);
                 it != std::sregex_iterator(); ++it) {
                const std::smatch& match = *it;
                const std::string name = match[2].str();
                if (ffi->functions.count(name)) continue;
                void* address = ffi->library.symbol(name, error);
                if (!address) continue;
                ffi::FfiFuncShim shim;
                shim.name = name;
                shim.address = address;
                shim.handles = &ffiHandles_;
                shim.signature.ret = cKind(match[1].str());
                std::string argsText = match[3].str();
                if (argsText != "void" && !argsText.empty()) {
                    size_t start = 0;
                    while (start <= argsText.size()) {
                        size_t comma = argsText.find(',', start);
                        std::string arg = argsText.substr(start, comma - start);
                        if (arg.find("...") != std::string::npos)
                            panicHere("KIRN-FFI-E0008: variadic C functions require a typed extern sidecar");
                        shim.signature.args.push_back(cKind(arg));
                        if (comma == std::string::npos) break;
                        start = comma + 1;
                    }
                }
                ffi->functions[name] = std::move(shim);
            }
            const std::regex stringDefinition(
                R"(const[ \t]+char[ \t]*\*[ \t]*([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(([^)]*)\)[ \t]*\{)");
            for (auto it = std::sregex_iterator(ctext.begin(), ctext.end(), stringDefinition);
                 it != std::sregex_iterator(); ++it) {
                const std::smatch& match = *it;
                const std::string name = match[1].str();
                if (ffi->functions.count(name)) continue;
                void* address = ffi->library.symbol(name, error);
                if (!address) continue;
                ffi::FfiFuncShim shim;
                shim.name = name;
                shim.address = address;
                shim.handles = &ffiHandles_;
                shim.signature.ret = ffi::Kind::CString;
                std::string argsText = match[2].str();
                if (argsText != "void" && !argsText.empty()) {
                    size_t start = 0;
                    while (start <= argsText.size()) {
                        size_t comma = argsText.find(',', start);
                        std::string arg = argsText.substr(start, comma - start);
                        if (arg.find("...") != std::string::npos)
                            panicHere("KIRN-FFI-E0008: variadic C functions require a typed extern sidecar");
                        shim.signature.args.push_back(ffi::Kind::CString);
                        if (comma == std::string::npos) break;
                        start = comma + 1;
                    }
                }
                ffi->functions[name] = std::move(shim);
            }
        }
    }
    auto env = makeChild(globals_);
    {
        std::lock_guard<std::mutex> lock(ffiLoadM_);
        // Another caller may have completed the same module while this one
        // was compiling; retain the first fully built module.
        if (ffiModules_.count(key)) {
            Value m = Value::module(key);
            m.typeName = "__loaded__:" + key;
            return m;
        }
        ffiModules_[key] = ffi;
        loadedModules_[key] = env;
    }
    for (const auto& [name, shim] : ffi->functions) {
        Value fn;
        fn.k = VK::Builtin;
        fn.bi = [shim](std::vector<Value>& args) { return shim.invokeScalar(args); };
        // `ffi->functions` is complete and will not rehash after module load;
        // retain the stable shim address for scalar benchmark/call dispatch.
        fn.ffiShim = const_cast<ffi::FfiFuncShim*>(&shim);
        env->vars[name] = std::move(fn);
    }
    Value m = Value::module(key);
    m.typeName = "__loaded__:" + key;
    return m;
}

Value Interpreter::loadModuleFile(const std::string& dottedRaw) {
    // accept explicit ".kn" suffixes (import "file1.kn")
    std::string dotted = dottedRaw;
    if (dotted.size() > 3 &&
        dotted.compare(dotted.size() - 3, 3, ".kn") == 0)
        dotted.erase(dotted.size() - 3);
    auto hit = loadedModules_.find(dotted);
    if (hit != loadedModules_.end()) {
        Value m = Value::module(dotted);
        m.typeName = "__loaded__:" + dotted;
        return m;
    }

    // import paths may use '.' or '/' separators (stdlib vs github style)
    std::string rel;
    for (char c : dotted) rel += (c == '.' || c == '/') ? '/' : c;
    std::string key = rel;                 // embedded-source lookup key
    rel += ".kn";

    std::string found, src;
    auto emb = embeddedSources_.find(key);
    if (emb != embeddedSources_.end()) {
        src = emb->second;
    } else {
        for (const auto& dir : stdlibDirs_) {
            std::string cand = dir + "/" + rel;
            if (readFileIfExists(cand, src)) {
                found = cand;
                break;
            }
            // package directory (installed under pats/): use entry file
            std::string pkgDir =
                dir + "/" + rel.substr(0, rel.size() - 3);   // strip ".kn"
            if (!pkgDir.empty() && std::filesystem::is_directory(pkgDir) &&
                resolvePackageEntry(pkgDir, found)) {
                readFileIfExists(found, src);
                break;
            }
        }
        if (found.empty()) {
            Value missing;
            missing.k = VK::None;      // sentinel: not a file-backed module
            return missing;
        }
    }

    DiagEngine diags;
    auto toks = Lexer(src, found, diags).lexAll();
    if (diags.errorCount() == 0) {
        prepro::Preprocessor pp(found, diags);
        prepro::applyCommandLineDefines(pp, preprocessorDefines_);
        toks = pp.run(std::move(toks));
    }
    std::vector<ast::StmtP> body;
    if (diags.errorCount() == 0) body = Parser(toks, diags).parseProgram();
    if (diags.errorCount() == 0) {
        sema::Checker chk(diags);
        chk.checkModule(body);
    }
    if (diags.errorCount() != 0) {
        for (const auto& d : diags.diags())
            if (d.sev == Sev::Error || d.sev == Sev::InternalError)
                std::cerr << found << ":" << d.line << ":" << d.col
                          << ": error: " << d.message << "\n";
        panicHere("module '" + dotted + "' failed to compile");
    }

    // keep the AST alive for the lifetime of the interpreter: bound function
    // closures point into it
    auto& prog = moduleAstCache_[dotted];
    prog = std::move(body);

    Env modEnv = makeChild(globals_);   // builtins visible inside the module
    auto& exports = moduleExports_[dotted];
    exports.clear();
    // Register before executing the body: a module whose evaluation re-enters
    // loadModuleFile for the same dotted name (directly, or through a value it
    // builds) would otherwise recurse until the stack overflows, because the
    // loadedModules_ entry is only written on the way out.
    loadedModules_[dotted] = modEnv;
    for (const auto& sp : prog) {
        const Stmt& s = *sp;
        switch (s.kind) {
            case ast::StKind::FuncDef: {
                if (s.externDef) break;
                if (s.pub && !s.privateDecl) exports.insert(s.name);
                const Stmt* fn = &s;
                Value v;
                v.k = VK::Builtin;
                // Carry parameter names so callers can pass named arguments
                // (`mod.f(x: 1)`); without this, named args are dropped and the
                // callee panics with "missing argument".
                v.biParams.reserve(fn->params.size());
                for (const auto& p : fn->params) v.biParams.push_back(p.name);
                v.bi = [this, fn, modEnv](std::vector<Value>& a) -> Value {
                    // POWER_PLAN §2: an `async fn` exported from a module
                    // schedules a task and returns its handle.
                    if (fn->isAsync) {
                        Value callee;
                        callee.k = VK::Fn;
                        callee.fn = fn;
                        callee.env = modEnv;
                        return spawnTask(std::move(callee), std::move(a));
                    }
                    CallFrameGuard guard(fn->name, fn->span.line, fn->span.col);
                    return runFunc(fn, a, {}, modEnv, nullptr);
                };
                modEnv->vars[s.name] = v;
                break;
            }
            case ast::StKind::ConstDecl:
            case ast::StKind::VarDecl:
                if (s.pub && !s.privateDecl && s.target) exports.insert(s.target->text);
                modEnv->vars[s.target->text] =
                    s.value ? eval(*s.value, modEnv) : Value::none();
                break;
            case ast::StKind::Assign:
            case ast::StKind::AugAssign:
            case ast::StKind::ExprStmt:
                exec(s, modEnv);
                break;
            case ast::StKind::StructDef:
                structs_[s.name] = &s;
                structEnv_[s.name] = modEnv;
                registerDerivedSerdeTraits(s, modEnv);
                // export `pub struct`/`pub class` through the module namespace
                // so consumers can reference `mod.Type` and construct it.
                if (s.pub && !s.privateDecl)
                    modEnv->vars[s.name] = Value::module("__struct__:" + s.name);
                if (s.pub && !s.privateDecl) exports.insert(s.name);
                break;
            case ast::StKind::EnumDef:
                enums_[s.name] = &s;
                registerEnumDerive(s);
                registerDerivedSerdeTraits(s, modEnv);
                if (s.pub && !s.privateDecl)
                    modEnv->vars[s.name] = Value::module("__enum__:" + s.name);
                if (s.pub && !s.privateDecl) exports.insert(s.name);
                break;
            case ast::StKind::TraitDef:
                traits_[s.name] = &s;
                if (s.pub && !s.privateDecl)
                    modEnv->vars[s.name] = Value::module("__trait__:" + s.name);
                if (s.pub && !s.privateDecl) exports.insert(s.name);
                break;
            case ast::StKind::Import: {
                if (s.foreignImport) {
                    Value dep = loadForeignModule(s.foreignLang, s.moduleName);
                    if (!s.fromImport) {
                        std::string bind = s.importAlias.empty() ? s.moduleName : s.importAlias;
                        size_t cut = bind.find_last_of("/.");
                        if (cut != std::string::npos) bind.erase(0, cut + 1);
                        modEnv->vars[bind] = dep;
                    } else {
                        for (const auto& item : s.importItems) {
                            const std::string& bind = item.alias.empty() ? item.name : item.alias;
                            modEnv->vars[bind] = moduleMember(dep.typeName, item.name);
                        }
                    }
                    break;
                }
                // modules importing other modules bind into their own namespace
                if (!s.fromImport) {
                    // A bare prebound-module name binds the native module, never
                    // a same-named file (see isPreboundModule).
                    Value dep;
                    if (isPreboundModule(s.moduleName))
                        dep = Value::none();
                    else
                        dep = loadModuleFile(s.moduleName);
                    // A prebound module must bind under the alias too: the old
                    // code only bound it when `importAlias` was empty, so
                    // `import sync as sysnc;` inside a module left `sysnc`
                    // undefined at call time.
                    std::string bind = s.importAlias.empty()
                                           ? s.moduleName
                                           : s.importAlias;
                    if (dep.k != VK::None)
                        modEnv->vars[bind] = dep;
                    else
                        modEnv->vars[bind] = Value::module(s.moduleName);
                } else {
                    Value dep = resolveModulePath(s.moduleName);
                    for (const auto& item : s.importItems) {
                        const std::string& bind =
                            item.alias.empty() ? item.name : item.alias;
                        if (dep.typeName.rfind("__loaded__:", 0) == 0) {
                            Value mv = moduleMember(dep.typeName, item.name);
                            modEnv->vars[bind] = mv;
                        } else {
                            modEnv->vars[bind] =
                                moduleMember(dep.typeName, item.name);
                        }
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    Value m = Value::module(dotted);
    m.typeName = "__loaded__:" + dotted;
    return m;
}

static std::string slugifyStr(const std::string& in) {
    std::string out;
    bool hyphen = false;
    for (char c : in) {
        unsigned char u = (unsigned char)c;
        if (isalnum(u)) {
            if (hyphen && !out.empty()) out += '-';
            hyphen = false;
            out += (char)tolower(u);
        } else if (!out.empty()) {
            hyphen = true;
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

static void dumpJson(const Value& v, std::string& out) {
    switch (v.k) {
        case VK::None:  out += "null"; break;
        case VK::Bool:  out += v.b ? "true" : "false"; break;
        case VK::Int:   out += std::to_string(v.i); break;
        case VK::Float: out += toStr(v); break;
        case VK::Str: {
            out += '"';
            for (char c : v.s) {
                switch (c) {
                    case '"':  out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\n': out += "\\n"; break;
                    default:   out += c;
                }
            }
            out += '"';
            break;
        }
        case VK::List:
        case VK::Tuple: {
            out += '[';
            for (size_t i = 0; i < v.vec->size(); ++i) {
                if (i) out += ", ";
                dumpJson((*v.vec)[i], out);
            }
            out += ']';
            break;
        }
        case VK::Dict: {
            out += '{';
            for (size_t i = 0; i < v.map->size(); ++i) {
                if (i) out += ", ";
                dumpJson((*v.map)[i].first, out);
                out += ": ";
                dumpJson((*v.map)[i].second, out);
            }
            out += '}';
            break;
        }
        default: out += "null";
    }
}

// ---- process spawning (POWER_PLAN §2.9) ------------------------------------
// A tiny POSIX-free-standing launcher: create temp files for stdin/stdout/stderr,
// fork+exec the argv, and hand back the pid and paths. `os.run` waits and reads
// them; `os.spawn` leaves the child running for `Child.wait`/`kill`.
namespace {
struct SpawnedProc {
    int pid = -1;
    std::string outPath, errPath, inPath;
};

#ifdef _WIN32
static std::mutex g_processM;
static std::unordered_map<int, HANDLE> g_processHandles;

static std::string windowsError(const char* operation) {
    DWORD code = GetLastError();
    char buffer[256]{};
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM |
                             FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                             buffer, sizeof buffer, nullptr);
    std::string message = n ? std::string(buffer, n) :
        ("error " + std::to_string(static_cast<unsigned long>(code)));
    while (!message.empty() && (message.back() == '\r' || message.back() == '\n'))
        message.pop_back();
    return std::string(operation) + ": " + message;
}

static std::string quoteWindowsArg(const std::string& arg) {
    if (arg.find_first_of(" \t\n\v\"") == std::string::npos)
        return arg;
    std::string out = "\"";
    size_t slashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++slashes;
        } else if (c == '"') {
            out.append(slashes * 2 + 1, '\\');
            out.push_back('"');
            slashes = 0;
        } else {
            out.append(slashes, '\\');
            slashes = 0;
            out.push_back(c);
        }
    }
    out.append(slashes * 2, '\\');
    out.push_back('"');
    return out;
}

static HANDLE processHandleFor(int pid) {
    std::lock_guard<std::mutex> lk(g_processM);
    auto it = g_processHandles.find(pid);
    return it == g_processHandles.end() ? nullptr : it->second;
}

static void forgetProcessHandle(int pid, HANDLE expected = nullptr) {
    HANDLE h = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_processM);
        auto it = g_processHandles.find(pid);
        if (it == g_processHandles.end() ||
            (expected && it->second != expected)) return;
        h = it->second;
        g_processHandles.erase(it);
    }
    if (h) CloseHandle(h);
}
#endif

// Set by the SIGINT handler; `sig_atomic_t` keeps the handler async-signal-safe.
static volatile sig_atomic_t g_ctrlC = 0;
#ifndef _WIN32
static void kirnCtrlCHandler(int) { g_ctrlC = 1; }
#endif

static bool launchProcess(const std::vector<std::string>& argv,
                          SpawnedProc& sp, std::string& err,
                          const std::string* input = nullptr) {
#ifndef _WIN32
    if (argv.empty() || argv[0].empty()) {
        err = "empty command";
        return false;
    }
    static std::atomic<uint64_t> seq{0};
    auto stamp = std::to_string((long long)::getpid()) + "_" +
                 std::to_string((unsigned long long)seq.fetch_add(1));
    auto base = std::filesystem::temp_directory_path() / ("kirn_proc_" + stamp);
    sp.outPath = base.string() + ".out";
    sp.errPath = base.string() + ".err";
    sp.inPath  = base.string() + ".in";
    for (const auto& p : {sp.outPath, sp.errPath, sp.inPath}) {
        std::ofstream touch(p, std::ios::binary | std::ios::trunc);
        if (!touch) { err = "cannot create temp file '" + p + "'"; return false; }
    }
    if (input) {
        std::ofstream in(sp.inPath, std::ios::binary | std::ios::trunc);
        if (!in) { err = "cannot write process stdin '" + sp.inPath + "'"; return false; }
        in.write(input->data(), (std::streamsize)input->size());
        if (!in) { err = "cannot write process stdin '" + sp.inPath + "'"; return false; }
    }
    // Build argv before fork: the child of a multithreaded process may only call
    // async-signal-safe functions, and allocating there could deadlock.
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& s : argv) cargv.push_back(const_cast<char*>(s.c_str()));
    cargv.push_back(nullptr);
    pid_t pid = fork();
    if (pid < 0) { err = "fork failed"; return false; }
    if (pid == 0) {
        int in  = ::open(sp.inPath.c_str(),  O_RDONLY);
        int out = ::open(sp.outPath.c_str(), O_WRONLY | O_TRUNC);
        int er  = ::open(sp.errPath.c_str(), O_WRONLY | O_TRUNC);
        if (in  >= 0) ::dup2(in,  0);
        if (out >= 0) ::dup2(out, 1);
        if (er  >= 0) ::dup2(er,  2);
        ::execvp(cargv[0], cargv.data());
        ::_exit(127);
    }
    sp.pid = (int)pid;
    return true;
#else
    if (argv.empty() || argv[0].empty()) {
        err = "empty command";
        return false;
    }
    static std::atomic<uint64_t> seq{0};
    auto stamp = std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) +
                 "_" + std::to_string(static_cast<unsigned long long>(seq.fetch_add(1)));
    auto base = std::filesystem::temp_directory_path() / ("kirn_proc_" + stamp);
    sp.outPath = base.string() + ".out";
    sp.errPath = base.string() + ".err";
    sp.inPath  = base.string() + ".in";
    if (input) {
        std::ofstream in(sp.inPath, std::ios::binary | std::ios::trunc);
        if (!in) { err = "cannot write process stdin '" + sp.inPath + "'"; return false; }
        in.write(input->data(), static_cast<std::streamsize>(input->size()));
        if (!in) { err = "cannot write process stdin '" + sp.inPath + "'"; return false; }
    } else {
        std::ofstream in(sp.inPath, std::ios::binary | std::ios::trunc);
        if (!in) { err = "cannot create process stdin '" + sp.inPath + "'"; return false; }
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE inHandle = CreateFileA(sp.inPath.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE outHandle = CreateFileA(sp.outPath.c_str(), GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE errHandle = CreateFileA(sp.errPath.c_str(), GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (inHandle == INVALID_HANDLE_VALUE || outHandle == INVALID_HANDLE_VALUE ||
        errHandle == INVALID_HANDLE_VALUE) {
        if (inHandle != INVALID_HANDLE_VALUE) CloseHandle(inHandle);
        if (outHandle != INVALID_HANDLE_VALUE) CloseHandle(outHandle);
        if (errHandle != INVALID_HANDLE_VALUE) CloseHandle(errHandle);
        err = windowsError("CreateFile");
        return false;
    }

    std::string commandLine;
    for (const auto& arg : argv) {
        if (!commandLine.empty()) commandLine.push_back(' ');
        commandLine += quoteWindowsArg(arg);
    }
    std::vector<char> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inHandle;
    si.hStdOutput = outHandle;
    si.hStdError = errHandle;
    PROCESS_INFORMATION pi{};
    BOOL created = CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr,
                                  TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(inHandle);
    CloseHandle(outHandle);
    CloseHandle(errHandle);
    if (!created) {
        err = windowsError("CreateProcess");
        return false;
    }
    CloseHandle(pi.hThread);
    sp.pid = static_cast<int>(pi.dwProcessId);
    {
        std::lock_guard<std::mutex> lk(g_processM);
        g_processHandles.emplace(sp.pid, pi.hProcess);
    }
    return true;
#endif
}

static int waitProcessCancelable(int pid) {
#ifndef _WIN32
    for (;;) {
        checkTaskCancellation();
        int status = 0;
        pid_t r = ::waitpid((pid_t)pid, &status, WNOHANG);
        if (r == (pid_t)pid) {
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
            return -1;
        }
        if (r < 0) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
#else
    HANDLE process = processHandleFor(pid);
    if (!process) return -1;
    for (;;) {
        checkTaskCancellation();
        DWORD result = WaitForSingleObject(process, 10);
        if (result == WAIT_OBJECT_0) {
            DWORD code = 1;
            if (!GetExitCodeProcess(process, &code)) code = 1;
            forgetProcessHandle(pid, process);
            return static_cast<int>(code);
        }
        if (result == WAIT_FAILED) {
            forgetProcessHandle(pid, process);
            return -1;
        }
    }
#endif
}

static std::optional<int> tryWaitProcess(int pid) {
#ifndef _WIN32
    int status = 0;
    pid_t r = ::waitpid((pid_t)pid, &status, WNOHANG);
    if (r == 0) return std::nullopt;
    if (r < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
#else
    HANDLE process = processHandleFor(pid);
    if (!process) return -1;
    DWORD state = STILL_ACTIVE;
    if (!GetExitCodeProcess(process, &state)) return -1;
    if (state == STILL_ACTIVE) return std::nullopt;
    forgetProcessHandle(pid, process);
    return static_cast<int>(state);
#endif
}

static std::string slurpFileCancelable(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::string out;
    char buf[64 * 1024];
    while (f) {
        checkTaskCancellation();
        f.read(buf, sizeof buf);
        std::streamsize got = f.gcount();
        if (got > 0) out.append(buf, (size_t)got);
    }
    return out;
}

static Value runProcess(const std::vector<std::string>& argv) {
    SpawnedProc sp;
    std::string err;
    if (!launchProcess(argv, sp, err)) panicHere(err);
    int code = -1;
    try {
        code = waitProcessCancelable(sp.pid);
    } catch (const SignalCancel&) {
#ifndef _WIN32
        ::kill((pid_t)sp.pid, SIGKILL);
        int status = 0;
        while (::waitpid((pid_t)sp.pid, &status, 0) < 0 && errno == EINTR) {}
#else
        HANDLE process = processHandleFor(sp.pid);
        if (process) {
            TerminateProcess(process, 1);
            WaitForSingleObject(process, INFINITE);
            forgetProcessHandle(sp.pid, process);
        }
#endif
        throw;
    }
    std::string out = slurpFileCancelable(sp.outPath);
    std::string errOut = slurpFileCancelable(sp.errPath);
    std::error_code ec;
    std::filesystem::remove(sp.outPath, ec);
    std::filesystem::remove(sp.errPath, ec);
    std::filesystem::remove(sp.inPath, ec);
    Value d = Value::dict();
    dictPutInPlace(d, Value::str("code"), Value::integer(code));
    dictPutInPlace(d, Value::str("stdout"), Value::str(std::move(out)));
    dictPutInPlace(d, Value::str("stderr"), Value::str(std::move(errOut)));
    return d;
}

static Value execProcess(const std::vector<std::string>& argv,
                         const std::string& input, int64_t timeoutSeconds) {
    SpawnedProc sp;
    std::string err;
    Value d = Value::dict();
    if (!launchProcess(argv, sp, err, &input)) {
        dictPutInPlace(d, Value::str("code"), Value::integer(-1));
        dictPutInPlace(d, Value::str("stdout"), Value::str(""));
        dictPutInPlace(d, Value::str("stderr"), Value::str(std::move(err)));
        dictPutInPlace(d, Value::str("timed_out"), Value::boolean(false));
        return d;
    }
    const auto deadline = timeoutSeconds > 0
        ? std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds)
        : std::chrono::steady_clock::time_point::max();
    int code = -1;
    bool timedOut = false;
    for (;;) {
        auto state = tryWaitProcess(sp.pid);
        if (state) { code = *state; break; }
        if (std::chrono::steady_clock::now() >= deadline) {
            timedOut = true;
#ifndef _WIN32
            ::kill((pid_t)sp.pid, SIGKILL);
            int status = 0;
            while (::waitpid((pid_t)sp.pid, &status, 0) < 0 && errno == EINTR) {}
#else
            HANDLE process = processHandleFor(sp.pid);
            if (process) {
                TerminateProcess(process, 1);
                WaitForSingleObject(process, INFINITE);
                forgetProcessHandle(sp.pid, process);
            }
#endif
            code = 124;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::string out = slurpFileCancelable(sp.outPath);
    std::string errOut = slurpFileCancelable(sp.errPath);
    std::error_code ec;
    std::filesystem::remove(sp.outPath, ec);
    std::filesystem::remove(sp.errPath, ec);
    std::filesystem::remove(sp.inPath, ec);
    dictPutInPlace(d, Value::str("code"), Value::integer(code));
    dictPutInPlace(d, Value::str("stdout"), Value::str(std::move(out)));
    dictPutInPlace(d, Value::str("stderr"), Value::str(std::move(errOut)));
    dictPutInPlace(d, Value::str("timed_out"), Value::boolean(timedOut));
    return d;
}

// ---- sockets (POWER_PLAN §2.7) ---------------------------------------------
using SocketFd = intptr_t;
static void forgetSocketTimeout(SocketFd fd);
static std::mutex g_tlsMutex;
static std::unordered_map<SocketFd, SSL*> g_tlsConnections;

static std::string tlsError(const std::string& prefix) {
    unsigned long code = ERR_get_error();
    char buffer[256] = {};
    if (code) ERR_error_string_n(code, buffer, sizeof(buffer));
    return prefix + (code ? ": " + std::string(buffer) : "");
}

static SSL* tlsFor(SocketFd fd) {
    std::lock_guard<std::mutex> lock(g_tlsMutex);
    auto it = g_tlsConnections.find(fd);
    return it == g_tlsConnections.end() ? nullptr : it->second;
}

static void forgetTls(SocketFd fd) {
    std::lock_guard<std::mutex> lock(g_tlsMutex);
    auto it = g_tlsConnections.find(fd);
    if (it != g_tlsConnections.end()) {
        SSL_shutdown(it->second);
        SSL_free(it->second);
        g_tlsConnections.erase(it);
    }
}
#ifdef _WIN32
using NativeSocket = SOCKET;
using SocketLen = int;
static constexpr SocketFd kInvalidSocket = static_cast<SocketFd>(INVALID_SOCKET);
static void ensureWinsock() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            panicHere("WSAStartup failed");
    });
}
static std::string socketErrorText() {
    return "winsock error " + std::to_string(WSAGetLastError());
}
static const char* addressErrorText(int error) { return gai_strerrorA(error); }
static bool socketInterrupted(int error) { return error == WSAEINTR; }
static bool socketInProgress(int error) {
    return error == WSAEINPROGRESS || error == WSAEWOULDBLOCK;
}
static void closeSocket(SocketFd fd) {
    if (fd != kInvalidSocket) {
        forgetTls(fd);
        ::closesocket(static_cast<SOCKET>(fd));
        forgetSocketTimeout(fd);
    }
}
static int setSocketOption(SocketFd fd, int level, int option,
                           const void* value, SocketLen len) {
    return ::setsockopt(static_cast<SOCKET>(fd), level, option,
                        static_cast<const char*>(value), len);
}
static int getSocketOption(SocketFd fd, int level, int option,
                           void* value, SocketLen* len) {
    return ::getsockopt(static_cast<SOCKET>(fd), level, option,
                        static_cast<char*>(value), len);
}
static bool setSocketNonblocking(SocketFd fd, bool enabled, std::string& err) {
    u_long mode = enabled ? 1UL : 0UL;
    if (ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode) != 0) {
        err = "ioctlsocket: " + socketErrorText();
        return false;
    }
    return true;
}
#else
using NativeSocket = int;
using SocketLen = socklen_t;
static constexpr SocketFd kInvalidSocket = -1;
static void ensureWinsock() {}
static std::string socketErrorText() { return std::strerror(errno); }
static const char* addressErrorText(int error) { return gai_strerror(error); }
static bool socketInterrupted(int error) { return error == EINTR; }
static bool socketInProgress(int error) { return error == EINPROGRESS; }
static void closeSocket(SocketFd fd) {
    if (fd != kInvalidSocket) {
        forgetTls(fd);
        ::close(fd);
        forgetSocketTimeout(fd);
    }
}
static int setSocketOption(SocketFd fd, int level, int option,
                           const void* value, SocketLen len) {
    return ::setsockopt(static_cast<int>(fd), level, option, value, len);
}
static int getSocketOption(SocketFd fd, int level, int option,
                           void* value, SocketLen* len) {
    return ::getsockopt(static_cast<int>(fd), level, option, value, len);
}
static bool setSocketNonblocking(SocketFd fd, bool enabled, std::string& err) {
    int flags = ::fcntl(static_cast<int>(fd), F_GETFL, 0);
    if (flags < 0 || ::fcntl(static_cast<int>(fd), F_SETFL,
                             enabled ? flags | O_NONBLOCK : flags) < 0) {
        err = "fcntl: " + socketErrorText();
        return false;
    }
    return true;
}
#endif

static std::mutex g_socketTimeoutMutex;
static std::unordered_map<SocketFd, int> g_socketTimeouts;

static void forgetSocketTimeout(SocketFd fd) {
    std::lock_guard<std::mutex> lock(g_socketTimeoutMutex);
    g_socketTimeouts.erase(fd);
}

static int socketTimeout(SocketFd fd) {
    std::lock_guard<std::mutex> lock(g_socketTimeoutMutex);
    auto it = g_socketTimeouts.find(fd);
    return it == g_socketTimeouts.end() ? -1 : it->second;
}

static void rememberSocketTimeout(SocketFd fd, int timeoutMs) {
    std::lock_guard<std::mutex> lock(g_socketTimeoutMutex);
    if (timeoutMs <= 0) g_socketTimeouts.erase(fd);
    else g_socketTimeouts[fd] = timeoutMs;
}

static SocketFd asSocket(const Value& value) {
    return value.k == VK::Int ? static_cast<SocketFd>(value.i) : kInvalidSocket;
}

static bool splitHostPort(const std::string& s, std::string& host,
                          std::string& port) {
    if (!s.empty() && s[0] == '[') {
        auto close = s.find(']');
        if (close == std::string::npos || close + 1 >= s.size() ||
            s[close + 1] != ':')
            return false;
        host = s.substr(1, close - 1);
        port = s.substr(close + 2);
        return true;
    }
    auto pos = s.rfind(':');
    if (pos == std::string::npos) return false;
    host = s.substr(0, pos);
    port = s.substr(pos + 1);
    if (host.empty()) host = "0.0.0.0";
    return true;
}

static std::string sockAddrStr(const sockaddr* sa, SocketLen len) {
    char host[NI_MAXHOST], serv[NI_MAXSERV];
    if (getnameinfo(sa, len, host, sizeof host, serv, sizeof serv,
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0)
        return "?";
    std::string h = host;
    if (h.find(':') != std::string::npos) h = "[" + h + "]";
    return h + ":" + serv;
}

static bool resolveAddr(const std::string& addr, int socktype, bool passive,
                        addrinfo*& out, std::string& err) {
    ensureWinsock();
    std::string host, port;
    if (!splitHostPort(addr, host, port)) {
        err = "address must be host:port (got '" + addr + "')";
        return false;
    }
    addrinfo hints{};
    hints.ai_socktype = socktype;
    hints.ai_family = AF_UNSPEC;
    if (passive) hints.ai_flags = AI_PASSIVE;
    int rc = getaddrinfo(host == "0.0.0.0" ? nullptr : host.c_str(),
                         port.c_str(), &hints, &out);
    if (rc != 0) {
        err = addressErrorText(rc);
        return false;
    }
    return true;
}

static SocketFd bindSocket(const std::string& addr, int socktype, std::string& bound,
                      std::string& err) {
    ensureWinsock();
    addrinfo* res = nullptr;
    if (!resolveAddr(addr, socktype, true, res, err)) return kInvalidSocket;
    SocketFd fd = kInvalidSocket;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = static_cast<SocketFd>(::socket(ai->ai_family, ai->ai_socktype,
                                            ai->ai_protocol));
        if (fd == kInvalidSocket) {
            // Preserve the actual kernel failure. Returning the generic
            // "bind failed" here made resource-policy and descriptor-limit
            // failures indistinguishable from an address collision.
            err = "socket: " + socketErrorText();
            continue;
        }
        int one = 1;
        setSocketOption(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (::bind(static_cast<NativeSocket>(fd), ai->ai_addr,
                   static_cast<int>(ai->ai_addrlen)) == 0) {
            if (socktype == SOCK_STREAM &&
                ::listen(static_cast<NativeSocket>(fd), 128) != 0) {
                err = "listen: " + socketErrorText();
                closeSocket(fd);
                fd = -1;
                continue;
            }
            sockaddr_storage ss{};
            SocketLen sl = sizeof ss;
            if (::getsockname(static_cast<NativeSocket>(fd), (sockaddr*)&ss, &sl) == 0)
                bound = sockAddrStr((sockaddr*)&ss, sl);
            break;
        }
        err = "bind: " + socketErrorText();
        closeSocket(fd);
        fd = kInvalidSocket;
    }
    freeaddrinfo(res);
    if (fd == kInvalidSocket && err.empty()) err = "bind failed";
    return fd;
}

static void waitSocketReady(SocketFd fd, short events);

static SocketFd connectSocket(const std::string& addr, int socktype,
                         std::string& peer, std::string& err) {
    ensureWinsock();
    addrinfo* res = nullptr;
    if (!resolveAddr(addr, socktype, false, res, err)) return kInvalidSocket;
    SocketFd fd = kInvalidSocket;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = static_cast<SocketFd>(::socket(ai->ai_family, ai->ai_socktype,
                                            ai->ai_protocol));
        if (fd == kInvalidSocket) continue;
        if (!setSocketNonblocking(fd, true, err)) {
            closeSocket(fd);
            fd = kInvalidSocket;
            continue;
        }
        int rc = ::connect(static_cast<NativeSocket>(fd), ai->ai_addr,
                           static_cast<int>(ai->ai_addrlen));
        int connectError = 0;
        if (rc < 0) {
#ifdef _WIN32
            connectError = WSAGetLastError();
#else
            connectError = errno;
#endif
        }
        if (rc < 0 && socketInProgress(connectError)) {
            try {
                waitSocketReady(fd, POLLOUT);
            } catch (...) {
                closeSocket(fd);
                freeaddrinfo(res);
                throw;
            }
            int soerr = 0;
            SocketLen sl = sizeof soerr;
            if (getSocketOption(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0) {
                rc = -1;
            } else if (soerr != 0) {
                rc = -1;
            } else {
                rc = 0;
            }
        }
        if (!setSocketNonblocking(fd, false, err)) rc = -1;
        if (rc == 0) {
            peer = addr;
            break;
        }
        err = "connect: " + socketErrorText();
        closeSocket(fd);
        fd = kInvalidSocket;
    }
    freeaddrinfo(res);
    if (fd == kInvalidSocket && err.empty()) err = "connect failed";
    return fd;
}

// Poll in short slices so blocking socket operations remain cooperative with
// Kirn task cancellation. The socket API stays blocking for callers; the
// readiness wait is the cancellation checkpoint.
static void waitSocketReady(SocketFd fd, short events) {
    const int timeoutMs = socketTimeout(fd);
    const auto deadline = timeoutMs > 0
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs)
        : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (g_currentTask && g_currentTask->aborted.load())
            throw SignalCancel{};
        int waitMs = 10;
        if (timeoutMs > 0) {
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) panicHere("socket timeout");
            waitMs = (int)std::min<int64_t>(remaining, 10);
        }
#ifdef _WIN32
        WSAPOLLFD p{static_cast<SOCKET>(fd), events, 0};
        int r = ::WSAPoll(&p, 1, waitMs);
#else
        pollfd p{static_cast<int>(fd), events, 0};
        int r = ::poll(&p, 1, waitMs);
#endif
        if (r > 0) return;
        if (r == 0 && timeoutMs > 0 &&
            std::chrono::steady_clock::now() >= deadline)
            panicHere("socket timeout");
        if (r < 0) {
#ifdef _WIN32
            int error = WSAGetLastError();
            if (!socketInterrupted(error))
                panicHere("socket poll: " + socketErrorText());
#else
            if (errno != EINTR)
                panicHere("socket poll: " + socketErrorText());
#endif
        }
    }
}
}  // namespace

Value Interpreter::moduleMember(const std::string& mod, const std::string& name) {
    // file-backed modules: look the member up in the module's namespace
    if (mod.rfind("__loaded__:", 0) == 0) {
        std::string dotted = mod.substr(11);
        auto it = loadedModules_.find(dotted);
        if (it == loadedModules_.end())
            panicHere("module '" + dotted + "' is not loaded");
        const Value* mv = it->second->find(name);
        auto ex = moduleExports_.find(dotted);
        // Imported module namespaces are implementation details of the file,
        // not declarations that need `pub`; preserve those bindings so a
        // module can re-export a sibling namespace. User values, however,
        // must be explicitly exported.
        const bool directBinding = it->second->vars.find(name) != it->second->vars.end();
        if (directBinding && mv && mv->k != VK::Module && ex != moduleExports_.end() &&
            ex->second.find(name) == ex->second.end())
            panicHere("module '" + dotted + "' has no exported member '" + name + "'");
        if (!mv || name.empty() || name[0] == '_') {
            const std::string dotted = mod.substr(11);
            if (dotted.rfind("c:", 0) == 0) {
                auto fi = ffiModules_.find(dotted);
                if (fi != ffiModules_.end()) {
                    std::string error;
                    void* address = fi->second->library.symbol(name, error);
                    if (!address)
                        panicHere("KIRN-FFI-E0007: symbol '" + name +
                                  "' was not found in '" + fi->second->library.path() + "'");
                    ffi::FfiFuncShim shim;
                    shim.name = name;
                    shim.address = address;
                    shim.handles = &ffiHandles_;
                    // Without a sidecar declaration, retain a deliberately
                    // conservative zero-argument/int ABI fallback. Typed
                    // declarations are required for arguments and strings.
                    shim.signature.ret = ffi::Kind::Int;
                    fi->second->functions[name] = shim;
                    Value fn;
                    fn.k = VK::Builtin;
                    fn.bi = [shim](std::vector<Value>& args) { return shim.invokeScalar(args); };
                    it->second->vars[name] = fn;
                    return fn;
                }
            }
            // A file-backed wrapper may re-export a native pseudo-module
            // (pat/error.kn wraps the native `error`). Members the file cannot
            // declare - notably `new`, a reserved keyword - still resolve from
            // the native module of the same base name.
            size_t dot = dotted.rfind('.');
            std::string base =
                dot == std::string::npos ? dotted : dotted.substr(dot + 1);
            if (isPreboundModule(base) && base != dotted)
                return moduleMember(base, name);
            panicHere("module '" + dotted + "' has no exported member '" +
                      name + "'");
        }
        return *mv;
    }

    if (mod == "sync") {
        if (name == "Mutex") return syncCtorMutex();
        if (name == "RwMutex" || name == "RWLock") return syncCtorRwMutex();
        if (name == "WaitGroup") return syncCtorWaitGroup();
        if (name == "Once") return syncCtorOnce();
        if (name == "Cond") return syncCtorCond();
        if (name == "Atomic") return syncCtorAtomic();
        panicHere("sync has no member '" + name + "'");
    }

    // M10: runtime reflection. `typeof` is the same name query; these members
    // expose the shape of a value (kind/type/fields/methods) and deep equality.
    if (mod == "reflect") {
        if (name == "type" || name == "typeof")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                return Value::str(a.empty() ? "none" : typeName(a[0]));
            });
        if (name == "kind_of" || name == "kind")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                return Value::str(a.empty() ? "none" : kindName(a[0]));
            });
        if (name == "type_info")
            return biFn({"x"}, [this](std::vector<Value>& a) -> Value {
                Value out = Value::dict();
                if (a.empty()) return out;
                const Value& x = a[0];
                const std::string tn = typeRefName(x);
                auto put = [&](const std::string& key, Value value) {
                    out.map->push_back({Value::str(key), std::move(value)});
                };
                auto strings = [](const std::vector<std::string>& xs) {
                    std::vector<Value> out;
                    for (const auto& s : xs) out.push_back(Value::str(s));
                    return Value::list(std::move(out));
                };
                put("kind", Value::str(kindName(x)));
                put("name", Value::str(tn));
                put("generic_params", Value::list());
                put("generic_args", Value::list());
                put("fields", Value::dict());
                put("methods", Value::list());
                put("variants", Value::list());

                auto setAt = [&](const std::string& key, Value value) {
                    for (auto& kv : *out.map)
                        if (kv.first.k == VK::Str && kv.first.s == key) {
                            kv.second = std::move(value);
                            return;
                        }
                };
                if (auto si = structs_.find(tn); si != structs_.end()) {
                    const ast::Stmt& st = *si->second;
                    std::vector<std::string> params;
                    for (const auto& tp : st.typeParams) params.push_back(tp.name);
                    setAt("generic_params", strings(params));

                    Value fields = Value::dict();
                    const std::vector<std::pair<std::string, Value>>* actual = nullptr;
                    if (x.k == VK::Struct) actual = &x.fields;
                    else if (x.k == VK::Heap && x.heap) actual = &x.heap->fields;
                    for (const auto& fd : st.fields) {
                        std::string ft = fd.type ? typeBaseName(*fd.type) : "";
                        if (actual)
                            for (const auto& f : *actual)
                                if (f.first == fd.name) { ft = typeName(f.second); break; }
                        fields.map->push_back({Value::str(fd.name), Value::str(ft)});
                    }
                    setAt("fields", std::move(fields));
                    std::vector<std::string> methods;
                    for (const auto& body : st.body)
                        if (body->kind == ast::StKind::FuncDef)
                            methods.push_back(body->name);
                    setAt("methods", strings(methods));
                    std::vector<std::string> actualArgs;
                    for (const auto& tp : st.typeParams) {
                        std::string arg = "";
                        for (const auto& fd : st.fields)
                            if (fd.type && fd.type->kind == ast::TyKind::Name &&
                                fd.type->name == tp.name && actual)
                                for (const auto& f : *actual)
                                    if (f.first == fd.name) arg = typeName(f.second);
                        actualArgs.push_back(arg.empty() ? "unknown" : arg);
                    }
                    setAt("generic_args", strings(actualArgs));
                }
                if (auto ei = enums_.find(tn); ei != enums_.end()) {
                    const ast::Stmt& st = *ei->second;
                    std::vector<std::string> params;
                    for (const auto& tp : st.typeParams) params.push_back(tp.name);
                    setAt("generic_params", strings(params));
                    std::vector<std::string> variants;
                    for (const auto& v : st.variants) variants.push_back(v.name);
                    setAt("variants", strings(variants));
                    std::vector<std::string> actualArgs;
                    for (const auto& tp : st.typeParams) {
                        std::string arg;
                        if (x.k == VK::EnumV)
                            for (const auto& v : st.variants) if (v.name == x.variant)
                                for (size_t i = 0; i < v.payload.size(); ++i)
                                    if (v.payload[i].type &&
                                        v.payload[i].type->kind == ast::TyKind::Name &&
                                        v.payload[i].type->name == tp.name &&
                                        i < x.payload.size())
                                        arg = typeName(x.payload[i]);
                        actualArgs.push_back(arg.empty() ? "unknown" : arg);
                    }
                    setAt("generic_args", strings(actualArgs));
                    if (x.k == VK::EnumV) {
                        for (const auto& v : st.variants) if (v.name == x.variant) {
                            Value fields = Value::dict();
                            for (size_t i = 0; i < v.payload.size(); ++i) {
                                std::string ft = v.payload[i].type
                                    ? typeBaseName(*v.payload[i].type) : "";
                                if (i < x.payload.size()) ft = typeName(x.payload[i]);
                                fields.map->push_back({Value::str(v.payload[i].name),
                                                       Value::str(ft)});
                            }
                            setAt("fields", std::move(fields));
                            break;
                        }
                    }
                }
                return out;
            });
        if (name == "fields")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                Value out = Value::dict();
                if (a.empty()) return out;
                const Value& x = a[0];
                const std::vector<std::pair<std::string, Value>>* fs = nullptr;
                if (x.k == VK::Struct) fs = &x.fields;
                else if (x.k == VK::Heap && x.heap) fs = &x.heap->fields;
                if (fs)
                    for (const auto& f : *fs)
                        out.map->push_back({Value::str(f.first), f.second});
                return out;
            });
        if (name == "field_names")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                std::vector<Value> names;
                if (a.empty()) return Value::list(std::move(names));
                const Value& x = a[0];
                const std::vector<std::pair<std::string, Value>>* fs = nullptr;
                if (x.k == VK::Struct) fs = &x.fields;
                else if (x.k == VK::Heap && x.heap) fs = &x.heap->fields;
                if (fs)
                    for (const auto& f : *fs)
                        names.push_back(Value::str(f.first));
                return Value::list(std::move(names));
            });
        if (name == "methods")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                std::vector<Value> out;
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto si = structs_.find(tn);
                if (si != structs_.end())
                    for (const auto& m : si->second->body)
                        if (m->kind == ast::StKind::FuncDef)
                            out.push_back(Value::str(m->name));
                for (const auto& imp : impls_)
                    if (imp.typeName == tn)
                        for (const auto& kv : imp.methods)
                            out.push_back(Value::str(kv.first));
                return Value::list(std::move(out));
            });
        if (name == "apply")
            return biFn({"decorator", "value", "args"},
                        [this](std::vector<Value>& a) -> Value {
                if (a.size() < 2)
                    panicHere("reflect.apply expects (decorator, value, args...)");
                std::vector<Value> argv;
                argv.push_back(a[1]);
                if (a.size() == 3 && a[2].k == VK::List && a[2].vec) {
                    for (const auto& v : *a[2].vec) argv.push_back(v);
                } else {
                    for (size_t i = 2; i < a.size(); ++i) argv.push_back(a[i]);
                }
                return callValue(a[0], std::move(argv), 0, 0);
            });
        if (name == "register_route")
            return biFn({"path", "method", "handler"},
                        [this](std::vector<Value>& a) -> Value {
                if (a.size() < 2)
                    panicHere("reflect.register_route expects (path, handler) or (path, method, handler)");
                Value rec = Value::dict();
                rec.map->push_back({Value::str("path"), a[0]});
                if (a.size() == 2) {
                    rec.map->push_back({Value::str("method"), Value::str("GET")});
                    rec.map->push_back({Value::str("handler"), a[1]});
                } else {
                    rec.map->push_back({Value::str("method"), a[1]});
                    rec.map->push_back({Value::str("handler"), a[2]});
                }
                routeDecorators_.push_back(std::move(rec));
                return Value::none();
            });
        if (name == "routes")
            return biFn({}, [this](std::vector<Value>&) -> Value {
                return Value::list(std::vector<Value>(routeDecorators_));
            });
        if (name == "register_inject")
            return biFn({"handler", "dependencies"},
                        [this](std::vector<Value>& a) -> Value {
                if (a.size() < 2)
                    panicHere("reflect.register_inject expects (handler, dependencies)");
                Value rec = Value::dict();
                rec.map->push_back({Value::str("handler"), a[0]});
                rec.map->push_back({Value::str("dependencies"), a[1]});
                injectionDecorators_.push_back(std::move(rec));
                return Value::none();
            });
        if (name == "injections")
            return biFn({}, [this](std::vector<Value>&) -> Value {
                return Value::list(std::vector<Value>(injectionDecorators_));
            });
        if (name == "register_json")
            return biFn({"handler"}, [this](std::vector<Value>& a) -> Value {
                if (a.empty()) panicHere("reflect.register_json expects a handler");
                jsonDecorators_.push_back(a[0]);
                return Value::none();
            });
        if (name == "json_handlers")
            return biFn({}, [this](std::vector<Value>&) -> Value {
                return Value::list(std::vector<Value>(jsonDecorators_));
            });
        if (name == "register_binding")
            return biFn({"name", "handler"}, [this](std::vector<Value>& a) -> Value {
                if (a.size() < 2)
                    panicHere("reflect.register_binding expects (name, handler)");
                Value rec = Value::dict();
                rec.map->push_back({Value::str("name"), a[0]});
                rec.map->push_back({Value::str("handler"), a[1]});
                bindingDecorators_.push_back(std::move(rec));
                return Value::none();
            });
        if (name == "bindings")
            return biFn({}, [this](std::vector<Value>&) -> Value {
                return Value::list(std::vector<Value>(bindingDecorators_));
            });
        if (name == "is_of_type")
            return biFn({"v", "t"}, [](std::vector<Value>& a) -> Value {
                if (a.size() < 2) return Value::boolean(false);
                return Value::boolean(typeName(a[0]) == typeRefName(a[1]));
            });
        if (name == "get_field")
            return biFn({"x", "name"}, [](std::vector<Value>& a) -> Value {
                if (a.size() < 2 || a[1].k != VK::Str)
                    panicHere("reflect.get_field expects (value, name)");
                const Value& x = a[0];
                const std::vector<std::pair<std::string, Value>>* fs = nullptr;
                if (x.k == VK::Struct) fs = &x.fields;
                else if (x.k == VK::Heap && x.heap) fs = &x.heap->fields;
                if (fs)
                    for (const auto& f : *fs)
                        if (f.first == a[1].s) return f.second;
                panicHere("reflect.get_field: no field '" + a[1].s + "' on " +
                          typeName(x));
            });
        if (name == "set_field")
            return biFn({"x", "name", "value"}, [](std::vector<Value>& a) -> Value {
                if (a.size() < 3 || a[1].k != VK::Str)
                    panicHere("reflect.set_field expects (value, name, value)");
                if (a[0].k == VK::Heap && a[0].heap)
                    for (auto& f : a[0].heap->fields)
                        if (f.first == a[1].s) {
                            f.second = a[2];
                            return Value::none();
                        }
                panicHere("reflect.set_field: '" + a[1].s +
                          "' is not a settable field on " + typeName(a[0]));
            });
        if (name == "has_field")
            return biFn({"x", "name"}, [](std::vector<Value>& a) -> Value {
                if (a.size() < 2 || a[1].k != VK::Str)
                    return Value::boolean(false);
                const Value& x = a[0];
                const std::vector<std::pair<std::string, Value>>* fs = nullptr;
                if (x.k == VK::Struct) fs = &x.fields;
                else if (x.k == VK::Heap && x.heap) fs = &x.heap->fields;
                if (fs)
                    for (const auto& f : *fs)
                        if (f.first == a[1].s) return Value::boolean(true);
                return Value::boolean(false);
            });
        if (name == "deep_equal")
            return biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
                if (a.size() < 2) return Value::boolean(false);
                return Value::boolean(valEq(a[0], a[1]));
            });
        if (name == "new")
            return biFn({"t", "fields"}, [this](std::vector<Value>& a) -> Value {
                if (a.empty())
                    panicHere("reflect.new expects a type reference");
                std::string tn = typeRefName(a[0]);
                auto si = structs_.find(tn);
                if (si == structs_.end())
                    panicHere("reflect.new: unknown struct '" + tn + "'");
                Value v = Value::structV(tn);
                for (const auto& fd : si->second->fields) {
                    if (fd.defaultValue)
                        v.fields.emplace_back(fd.name, eval(*fd.defaultValue,
                                                            globals_));
                    else if (auto def = containerDefaultFor(fd.type))
                        v.fields.emplace_back(fd.name, std::move(*def));
                    else if (fd.type && fd.type->kind == ast::TyKind::Name) {
                        const std::string& ft = fd.type->name;
                        if (ft == "Int" || ft == "int" || ft == "i64" ||
                            ft == "i32" || ft == "i16" || ft == "i8" ||
                            ft == "u64" || ft == "u32" || ft == "u16" ||
                            ft == "u8")
                            v.fields.emplace_back(fd.name, Value::integer(0));
                        else if (ft == "f64" || ft == "f32" || ft == "float" ||
                                 ft == "Float")
                            v.fields.emplace_back(fd.name, Value::floating(0.0));
                        else if (ft == "bool" || ft == "Bool")
                            v.fields.emplace_back(fd.name, Value::boolean(false));
                        else if (ft == "str" || ft == "String" ||
                                 ft == "string" || ft == "Str")
                            v.fields.emplace_back(fd.name, Value::str(""));
                        else
                            v.fields.emplace_back(fd.name, Value::none());
                    } else
                        v.fields.emplace_back(fd.name, Value::none());
                }
                // POWER_PLAN §3: optional overrides for reflection serde —
                // `reflect.new(T, {field: value, ...})`.
                if (a.size() > 1 && a[1].k == VK::Dict && a[1].map)
                    for (auto& f : v.fields)
                        for (const auto& kv : *a[1].map)
                            if (kv.first.k == VK::Str && kv.first.s == f.first)
                                f.second = kv.second;
                return v;
            });
        if (name == "sizeof" || name == "size_of")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                if (a.empty()) return Value::integer(0);
                const Value& x = a[0];
                if (x.k == VK::List || x.k == VK::Tuple || x.k == VK::Set ||
                    x.k == VK::Gen || x.k == VK::Deque)
                    return Value::integer(x.vec ? (int64_t)x.vec->size() : 0);
                if (x.k == VK::Dict || x.k == VK::Counter)
                    return Value::integer(x.map ? (int64_t)x.map->size() : 0);
                if (x.k == VK::Str) return Value::integer((int64_t)x.s.size());
                return Value::integer(0);
            });
        // POWER_PLAN §3: enum introspection + construction for reflection-based
        // serde.
        if (name == "variant")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k != VK::EnumV)
                    panicHere("reflect.variant expects an enum value");
                return Value::str(a[0].variant);
            });
        if (name == "payload")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                Value out = Value::list();
                if (!a.empty() && a[0].k == VK::EnumV)
                    for (const auto& p : a[0].payload) out.vec->push_back(p);
                return out;
            });
        if (name == "variants")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                std::vector<Value> out;
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto ei = enums_.find(tn);
                if (ei != enums_.end())
                    for (const auto& var : ei->second->variants)
                        out.push_back(Value::str(var.name));
                return Value::list(std::move(out));
            });
        if (name == "enum_payload_names")
            return biFn({"t", "variant"}, [this](std::vector<Value>& a) -> Value {
                std::vector<Value> out;
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                std::string var = a.size() > 1 && a[1].k == VK::Str ? a[1].s : "";
                auto ei = enums_.find(tn);
                if (ei != enums_.end())
                    for (const auto& v : ei->second->variants)
                        if (v.name == var) {
                            for (const auto& pd : v.payload)
                                out.push_back(Value::str(pd.name));
                            break;
                        }
                return Value::list(std::move(out));
            });
        if (name == "enum_payload_type_names")
            return biFn({"t", "variant"}, [this](std::vector<Value>& a) -> Value {
                std::vector<Value> out;
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                std::string var = a.size() > 1 && a[1].k == VK::Str ? a[1].s : "";
                auto ei = enums_.find(tn);
                if (ei != enums_.end())
                    for (const auto& v : ei->second->variants)
                        if (v.name == var) {
                            for (const auto& pd : v.payload)
                                out.push_back(Value::str(
                                    pd.type ? typeBaseName(*pd.type) : ""));
                            break;
                        }
                return Value::list(std::move(out));
            });
        if (name == "enum_new")
            return biFn({"t", "variant", "payload"},
                        [this](std::vector<Value>& a) -> Value {
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                std::string var =
                    a.size() > 1 && a[1].k == VK::Str ? a[1].s : "";
                auto ei = enums_.find(tn);
                if (ei == enums_.end())
                    panicHere("reflect.enum_new: unknown enum '" + tn + "'");
                const ast::Variant* vd = nullptr;
                for (const auto& v : ei->second->variants)
                    if (v.name == var) { vd = &v; break; }
                if (!vd)
                    panicHere("reflect.enum_new: enum '" + tn +
                              "' has no variant '" + var + "'");
                Value ev = Value::enumV(tn, var);
                std::vector<Value> pls;
                if (a.size() > 2 && a[2].k == VK::List && a[2].vec)
                    pls = *a[2].vec;
                for (size_t i = 0; i < vd->payload.size(); ++i)
                    ev.payload.push_back(i < pls.size() ? pls[i] : Value::none());
                return ev;
            });
        // POWER_PLAN §3: resolve a struct/enum name to a type reference value.
        if (name == "type_ref")
            return biFn({"name"}, [this](std::vector<Value>& a) -> Value {
                std::string n = (!a.empty() && a[0].k == VK::Str) ? a[0].s : "";
                if (structs_.count(n)) return Value::module("__struct__:" + n);
                if (enums_.count(n)) return Value::module("__enum__:" + n);
                return Value::none();
            });
        // POWER_PLAN §3: declared field type names for a struct type reference.
        if (name == "field_type_names")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                Value out = Value::dict();
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto si = structs_.find(tn);
                if (si != structs_.end())
                    for (const auto& fd : si->second->fields)
                        out.map->push_back(
                            {Value::str(fd.name),
                             Value::str(fd.type ? typeBaseName(*fd.type) : "")});
                return out;
            });
        // POWER_PLAN §3: first-level generic arg names per field
        // (`tags: list[Str]` -> tags => ["Str"]).
        if (name == "field_generics")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                Value out = Value::dict();
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto si = structs_.find(tn);
                if (si != structs_.end())
                    for (const auto& fd : si->second->fields) {
                        Value g = Value::list();
                        if (fd.type)
                            for (const auto& gn : typeGenericNames(*fd.type))
                                g.vec->push_back(Value::str(gn));
                        out.map->push_back({Value::str(fd.name), std::move(g)});
                    }
                return out;
            });
        // POWER_PLAN §3.2: attribute introspection for serde options.
        // `type_attrs`/`field_attrs`/`variant_attrs` expose the parsed
        // `@[serde(...)]` decorators as data so `pat.codec` can honour
        // rename/rename_all/skip/flatten/tag/deny_unknown_fields/transparent.
        if (name == "type_attrs")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto si = structs_.find(tn);
                if (si != structs_.end())
                    return decoratorsValue(si->second->decorators);
                auto ei = enums_.find(tn);
                if (ei != enums_.end())
                    return decoratorsValue(ei->second->decorators);
                return Value::dict();
            });
        if (name == "field_attrs")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                Value out = Value::dict();
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto si = structs_.find(tn);
                if (si != structs_.end())
                    for (const auto& fd : si->second->fields)
                        out.map->push_back(
                            {Value::str(fd.name),
                             decoratorsValue(fd.decorators)});
                return out;
            });
        if (name == "variant_attrs")
            return biFn({"t"}, [this](std::vector<Value>& a) -> Value {
                Value out = Value::dict();
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                auto ei = enums_.find(tn);
                if (ei != enums_.end())
                    for (const auto& var : ei->second->variants)
                        out.map->push_back(
                            {Value::str(var.name),
                             decoratorsValue(var.decorators)});
                return out;
            });
        if (name == "payload_attrs")
            return biFn({"t", "variant"},
                        [this](std::vector<Value>& a) -> Value {
                Value out = Value::list();
                std::string tn = a.empty() ? std::string() : typeRefName(a[0]);
                std::string var =
                    a.size() > 1 && a[1].k == VK::Str ? a[1].s : "";
                auto ei = enums_.find(tn);
                if (ei != enums_.end())
                    for (const auto& v : ei->second->variants)
                        if (v.name == var) {
                            for (const auto& pd : v.payload)
                                out.vec->push_back(
                                    decoratorsValue(pd.decorators));
                            break;
                        }
                return out;
            });
        // `case(name, rule, "field"|"variant")` — serde rename_all rules.
        if (name == "case")
            return biFn({"name", "rule", "kind"},
                        [](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k != VK::Str)
                    panicHere("reflect.case expects (name, rule, kind)");
                std::string rule = a.size() > 1 ? toStr(a[1]) : "";
                std::string kind = a.size() > 2 ? toStr(a[2]) : "field";
                return Value::str(
                    serdeCase(a[0].s, rule, kind == "variant"));
            });
        // `fn(name)` — resolve a function value by name for attribute hooks
        // (`serialize_with`, `default = "…"`, …). Serde paths look like
        // `crate::helpers::skip`; only the final segment is used. The lookup
        // walks the entry globals, then every loaded module, then each struct's
        // defining module, so a hook defined beside the type is found even when
        // the encoder itself runs inside `pat.codec`.
        if (name == "fn")
            return biFn({"name"}, [this](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k != VK::Str)
                    panicHere("reflect.fn expects a function name");
                std::string path = a[0].s;
                auto pos = path.rfind("::");
                std::string nm =
                    pos == std::string::npos ? path : path.substr(pos + 2);
                if (const Value* v = globals_ ? globals_->find(nm) : nullptr)
                    return *v;
                // Plain top-level functions are not bound in `globals_`; they
                // live in `funcs_` and are materialized on lookup.
                if (auto fi = funcs_.find(nm); fi != funcs_.end()) {
                    Value f;
                    f.k = VK::Fn;
                    f.fn = fi->second;
                    f.env = globals_;
                    return f;
                }
                for (const auto& [mn, me] : loadedModules_) {
                    (void)mn;
                    if (!me) continue;
                    if (const Value* v = me->find(nm)) return *v;
                }
                for (const auto& [sn, se] : structEnv_) {
                    (void)sn;
                    if (!se) continue;
                    if (const Value* v = se->find(nm)) return *v;
                }
                panicHere("reflect.fn: no function '" + nm + "'");
                return Value::none();
            });
        panicHere("reflect has no member '" + name + "'");
    }

    if (mod == "math") {
        if (name == "pi") return Value::floating(3.14159265358979323846);
        if (name == "e")  return Value::floating(2.71828182845904523536);
        if (name == "tau") return Value::floating(6.28318530717958647692);
        if (name == "inf") return Value::floating(HUGE_VAL);
        if (name == "nan") return Value::floating(NAN);
        if (name == "min" || name == "max") {
            bool isMin = name == "min";
            return biFn({"a", "b"}, [isMin](std::vector<Value>& a) -> Value {
                double x = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                double y = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                return Value::floating(isMin ? std::fmin(x, y) : std::fmax(x, y));
            });
        }
        if (name == "copysign")
            return biFn({"x", "sign"}, [](std::vector<Value>& a) -> Value {
                double x = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                double s = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                return Value::floating(std::copysign(x, s));
            });
        if (name == "fmod")
            return biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
                double x = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                double y = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                return Value::floating(std::fmod(x, y));
            });
        if (name == "floor_div")
            return biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
                int64_t x = a[0].k == VK::Int ? a[0].i : checkedFloatToInt(a[0].d, "math.floor_div");
                int64_t y = a[1].k == VK::Int ? a[1].i : checkedFloatToInt(a[1].d, "math.floor_div");
                if (y == 0) panicHere("math.floor_div: division by zero");
                int64_t q = x / y, r = x % y;
                if (r != 0 && ((r < 0) != (y < 0))) --q;
                return Value::integer(q);
            });
        if (name == "pow")
            return biFn({"a", "b"}, [](std::vector<Value>& a) -> Value {
                double x = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                double y = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                return Value::floating(std::pow(x, y));
            });
        if (name == "atan2")
            return biFn({"y", "x"}, [](std::vector<Value>& a) -> Value {
                double y = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                double x = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                return Value::floating(std::atan2(y, x));
            });
        if (name == "fma")
            return biFn({"a", "b", "c"}, [](std::vector<Value>& a) -> Value {
                double x = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                double y = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                double z = a[2].k == VK::Int ? (double)a[2].i : a[2].d;
                return Value::floating(std::fma(x, y, z));
            });
        if (name == "gamma")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                return Value::floating(std::tgamma(d));
            });
        if (name == "lgamma")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                return Value::floating(std::lgamma(d));
            });
        if (name == "log")
            return biFn({"x", "base"}, [](std::vector<Value>& a) -> Value {
                double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                if (a.size() > 1 && (a[1].k == VK::Int || a[1].k == VK::Float)) {
                    double b = a[1].k == VK::Int ? (double)a[1].i : a[1].d;
                    return Value::floating(std::log(d) / std::log(b));
                }
                return Value::floating(std::log(d));
            });
        if (name == "round")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                return Value::integer(checkedFloatToInt(std::nearbyint(d), "math.round"));
            });
        if (name == "trunc")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                return Value::integer(checkedFloatToInt(std::trunc(d), "math.trunc"));
            });
        double (*impl)(double) = nullptr;
        if      (name == "sqrt")  impl = &std::sqrt;
        else if (name == "sin")   impl = &std::sin;
        else if (name == "cos")   impl = &std::cos;
        else if (name == "tan")   impl = &std::tan;
        else if (name == "asin")  impl = &std::asin;
        else if (name == "acos")  impl = &std::acos;
        else if (name == "atan")  impl = &std::atan;
        else if (name == "sinh")  impl = &std::sinh;
        else if (name == "cosh")  impl = &std::cosh;
        else if (name == "tanh")  impl = &std::tanh;
        else if (name == "log2")  impl = &std::log2;
        else if (name == "log10") impl = &std::log10;
        else if (name == "ln")    impl = &std::log;
        else if (name == "floor") impl = &std::floor;
        else if (name == "ceil")  impl = &std::ceil;
        else if (name == "exp")   impl = &std::exp;
        if (impl)
            return biFn({"x"}, [impl](std::vector<Value>& a) -> Value {
                double d = a[0].k == VK::Int ? (double)a[0].i : a[0].d;
                return Value::floating(impl(d));
            });
        if (name == "abs")
            return biFn({"x"}, [](std::vector<Value>& a) -> Value {
                if (a[0].k == VK::Int)
                    return Value::integer(a[0].i < 0 ? -a[0].i : a[0].i);
                return Value::floating(std::fabs(a[0].d));
            });
        panicHere("math has no member '" + name + "'");
    }

    if (mod == "time") {
        if (name == "sleep")
            return biFn({"ms"}, [](std::vector<Value>& a) -> Value {
                int64_t ms = a.empty() || a[0].k != VK::Int ? 0 : a[0].i;
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                return Value::none();
            });
        if (name == "after")
            return biFn({"ms"}, [](std::vector<Value>& a) -> Value {
                Value t;
                t.k = VK::Timer;
                t.deadlineMs = nowMs() + (a[0].k == VK::Int ? a[0].i : 0);
                return t;
            });
        // A timer that fires at an absolute epoch-millisecond deadline. Backs
        // `sleep_until`/`timeout_at` (POWER_PLAN §2.8), which name an Instant.
        if (name == "after_at")
            return biFn({"deadline_ms"}, [](std::vector<Value>& a) -> Value {
                Value t;
                t.k = VK::Timer;
                t.deadlineMs =
                    a.empty() || a[0].k != VK::Int ? nowMs() : a[0].i;
                return t;
            });
        if (name == "now")
            return biFn({}, [](std::vector<Value>&) -> Value {
                return Value::integer(nowMs());
            });
        if (name == "monotonic")
            return biFn({}, [](std::vector<Value>&) -> Value {
                static const auto start = std::chrono::steady_clock::now();
                return Value::integer(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count());
            });
        if (name == "perf_counter")
            return biFn({}, [](std::vector<Value>&) -> Value {
                static const auto start = std::chrono::steady_clock::now();
                return Value::floating(std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - start).count());
            });
        if (name == "process_time")
            return biFn({}, [](std::vector<Value>&) -> Value {
                return Value::floating((double)std::clock() / (double)CLOCKS_PER_SEC);
            });
        if (name == "local_breakdown" || name == "utc_breakdown")
            return biFn({"ms"}, [name](std::vector<Value>& a) -> Value {
                int64_t ms = a.empty() || a[0].k != VK::Int ? nowMs() : a[0].i;
                std::time_t seconds = static_cast<std::time_t>(ms / 1000);
                std::tm tm{};
#ifdef _WIN32
                if (name == "local_breakdown") localtime_s(&tm, &seconds);
                else gmtime_s(&tm, &seconds);
#else
                if (name == "local_breakdown") localtime_r(&seconds, &tm);
                else gmtime_r(&seconds, &tm);
#endif
                Value out = Value::dict();
                auto put = [&out](const char* key, int64_t value) {
                    out.map->push_back({Value::str(key), Value::integer(value)});
                };
                put("year", tm.tm_year + 1900);
                put("month", tm.tm_mon + 1);
                put("day", tm.tm_mday);
                put("hour", tm.tm_hour);
                put("min", tm.tm_min);
                put("sec", tm.tm_sec);
                put("wday", tm.tm_wday);
                put("yday", tm.tm_yday);
                put("isdst", tm.tm_isdst > 0 ? 1 : 0);
                put("ms", ms % 1000);
                return out;
            });
        // Wait on a task handle until it finishes or `ms` elapses: returns true
        // if the task completed (ready), false on timeout. `pat.async.timeout`
        // is built on this - it cannot be a plain `await` because the whole
        // point is to stop waiting before the task does.
        if (name == "wait") {
            return biFn({"handle", "ms"}, [](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k != VK::ThreadH) return Value::boolean(true);
                auto t = a[0].thread;
                if (!t) return Value::boolean(true);
                int64_t ms = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                auto end = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(std::max<int64_t>(0, ms));
                for (;;) {
                    {
                        std::lock_guard<std::mutex> lk(t->m);
                        if (t->done) return Value::boolean(true);
                    }
                    if (ms <= 0 || std::chrono::steady_clock::now() >= end)
                        return Value::boolean(false);
                    if (TaskScheduler::helpCurrent()) continue;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        }
        panicHere("time has no member '" + name + "'");
    }

    // POWER_PLAN §4: rayon-like data parallelism. `join`/`invoke` run Kirn
    // closures on OS threads and block until the results are ready (reusing the
    // task machinery that backs `spawn`/`await`), and the thread-info queries
    // back `pat.parallel`'s pool sizing.
    if (mod == "parallel") {
        if (name == "join")
            return biFn({"a", "b"}, [this](std::vector<Value>& a) -> Value {
                if (a.size() < 2)
                    panicHere("parallel.join expects (fn, fn)");
                Value h = spawnTask(a[0], {});
                Value rb = callValue(a[1], {}, 0, 0);
                Value ra = awaitTask(h);
                Value out = Value::list();
                out.vec->push_back(ra);
                out.vec->push_back(rb);
                return out;
            });
        if (name == "invoke")
            return biFn({"fns"}, [this](std::vector<Value>& a) -> Value {
                Value out = Value::list();
                if (a.empty() || a[0].k != VK::List) return out;
                const auto& fns = *a[0].vec;
                std::vector<Value> handles;
                for (size_t i = 0; i + 1 < fns.size(); ++i)
                    handles.push_back(spawnTask(fns[i], {}));
                Value last = Value::none();
                if (!fns.empty()) last = callValue(fns.back(), {}, 0, 0);
                for (auto& h : handles)
                    out.vec->push_back(awaitTask(h));
                out.vec->push_back(last);
                return out;
            });
        if (name == "current_num_threads")
            return biFn({}, [this](std::vector<Value>&) -> Value {
                return Value::integer(static_cast<int64_t>(taskScheduler_->size()));
            });
        if (name == "current_thread_index")
            return biFn({}, [](std::vector<Value>&) -> Value {
                return Value::integer(static_cast<int64_t>(TaskScheduler::workerIndex()));
            });
        // POWER_PLAN §4.1: a cooperative scheduling hint for spinning workers.
        if (name == "yield_now")
            return biFn({}, [](std::vector<Value>&) -> Value {
                std::this_thread::yield();
                return Value::none();
            });
        panicHere("parallel has no member '" + name + "'");
    }

    if (mod == "io") {
        if (name == "open")
            return biFn({"path", "mode"}, [](std::vector<Value>& a) -> Value {
                Value f;
                f.k = VK::File;
                f.s = toStr(a[0]);
                f.file = std::make_shared<FileImpl>();
                f.file->path = f.s;
                f.file->mode = a.size() > 1 ? toStr(a[1]) : "a+";
                if (f.file->mode != "r" && f.file->mode != "w" &&
                    f.file->mode != "a" && f.file->mode != "r+" &&
                    f.file->mode != "w+" && f.file->mode != "a+")
                    panicHere("io.open: mode must be r, w, a, r+, w+, or a+");
                if (f.file->mode == "w" || f.file->mode == "w+") {
                    std::ofstream trunc(f.s, std::ios::binary | std::ios::trunc);
                    if (!trunc) panicHere("io.open: cannot open '" + f.s + "'");
                } else if (f.file->mode == "a" || f.file->mode == "a+") {
                    std::ofstream create(f.s, std::ios::binary | std::ios::app);
                    if (!create) panicHere("io.open: cannot open '" + f.s + "'");
                    create.close();
                }
                return f;
            });
        panicHere("io has no member '" + name + "'");
    }

    if (mod == "mem") {
        if (name == "Arena")
            return biFn({}, [](std::vector<Value>&) -> Value {
                Value a;
                a.k = VK::Arena;
                a.arenaUsed = std::make_shared<size_t>(0);
                return a;
            });
        panicHere("mem has no member '" + name + "'");
    }

    if (mod == "json" && name == "dumps")
        return biFn({"value"}, [](std::vector<Value>& a) -> Value {
            std::string out;
            dumpJson(a[0], out);
            return Value::str(out);
        });

    if (mod == "text" && name == "slug") return Value::module("text.slug");

    if (mod == "text.slug" && name == "slugify")
        return biFn({"text"}, [](std::vector<Value>& a) -> Value {
            return Value::str(slugifyStr(toStr(a[0])));
        });

    // Phase 0 byte substrate. The value representation and constructors are
    // already shared with the language-level `bytes(...)` builtin; this module
    // exposes the explicit stdlib-style names without duplicating storage.
    if (mod == "bytes") {
        auto makeBytes = [] {
            return biFn({"value"}, [](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k == VK::None) {
                    Value v = Value::str(""); v.k = VK::Bytes; return v;
                }
                if (a[0].k == VK::Bytes) return a[0];
                std::string s;
                if (a[0].k == VK::ByteArray) s = a[0].bstr ? *a[0].bstr : "";
                else if (a[0].k == VK::View) s = bytesData(a[0]);
                else if (a[0].k == VK::Str) s = a[0].s;
                else if (a[0].k == VK::List) {
                    for (auto& e : *a[0].vec) s.push_back((char)(e.i & 0xff));
                } else panicHere("bytes.Bytes: unsupported operand");
                Value v = Value::str(std::move(s)); v.k = VK::Bytes; return v;
            });
        };
        if (name == "Bytes") {
            return makeBytes();
        }
        if (name == "new") return makeBytes();
        if (name == "len")
            return biFn({"value"}, [](std::vector<Value>& a) -> Value {
                return Value::integer((int64_t)bytesData(a[0]).size());
            });
        if (name == "get")
            return biFn({"value", "index"}, [](std::vector<Value>& a) -> Value {
                std::string s = bytesData(a[0]);
                int64_t i = a.size() > 1 ? a[1].i : 0;
                if (i < 0) i += (int64_t)s.size();
                if (i < 0 || (size_t)i >= s.size()) panicHere("bytes.get: index out of range");
                return Value::integer((unsigned char)s[(size_t)i]);
            });
        if (name == "slice")
            return biFn({"value", "start", "end"}, [](std::vector<Value>& a) -> Value {
                std::string s = bytesData(a[0]);
                int64_t n = (int64_t)s.size();
                int64_t first = a.size() > 1 ? a[1].i : 0;
                int64_t last = a.size() > 2 && a[2].k != VK::None ? a[2].i : n;
                if (first < 0) first += n;
                if (last < 0) last += n;
                first = std::max<int64_t>(0, std::min(first, n));
                last = std::max<int64_t>(first, std::min(last, n));
                Value out = Value::str(s.substr((size_t)first, (size_t)(last - first)));
                out.k = VK::Bytes;
                return out;
            });
        if (name == "concat")
            return biFn({"left", "right"}, [](std::vector<Value>& a) -> Value {
                Value out = Value::str(bytesData(a[0]) + bytesData(a[1]));
                out.k = VK::Bytes;
                return out;
            });
        if (name == "from_str")
            return biFn({"value"}, [](std::vector<Value>& a) -> Value {
                Value out = Value::str(toStr(a[0])); out.k = VK::Bytes; return out;
            });
        if (name == "to_str")
            return biFn({"value"}, [](std::vector<Value>& a) -> Value {
                return Value::str(bytesData(a[0]));
            });
        if (name == "hex")
            return biFn({"value"}, [](std::vector<Value>& a) -> Value {
                static const char* digits = "0123456789abcdef";
                std::string out;
                for (unsigned char c : bytesData(a[0])) {
                    out.push_back(digits[c >> 4]); out.push_back(digits[c & 15]);
                }
                return Value::str(std::move(out));
            });
        if (name == "unhex")
            return globals_->vars["fromhex"];
        panicHere("bytes has no member '" + name + "'");
    }

    // Phase 0 process/system streams. `stdin`, `stdout`, and `stderr` are
    // module values so their methods remain discoverable and composable.
    if (mod == "sys") {
        if (name == "stdin" || name == "stdout" || name == "stderr")
            return Value::module("sys." + name);
        if (name == "argv") {
            Value out = Value::list();
            for (const auto& arg : argv_) out.vec->push_back(Value::str(arg));
            return out;
        }
        if (name == "platform") return Value::str("linux");
        if (name == "version") return Value::str("kirn");
        if (name == "exit")
            return biFn({"code"}, [](std::vector<Value>& a) -> Value {
                std::exit(a.empty() || a[0].k != VK::Int ? 0 : (int)a[0].i);
            });
        panicHere("sys has no member '" + name + "'");
    }
    if (mod == "sys.stdin" && name == "read_line")
        return biFn({}, [](std::vector<Value>&) -> Value {
            std::string line;
            if (!std::getline(std::cin, line)) return Value::none();
            return Value::str(std::move(line));
        });
    if ((mod == "sys.stdout" || mod == "sys.stderr") && name == "write")
        return biFn({"value"}, [mod](std::vector<Value>& a) -> Value {
            std::ostream& out = mod == "sys.stderr" ? std::cerr : std::cout;
            out << toStr(a.size() > 0 ? a[0] : Value::none());
            out.flush();
            return Value::none();
        });

    if (mod == "socket") {
        static const char* names[] = {
            "tcp_bind", "tcp_accept", "tcp_connect", "tcp_read", "tcp_write",
            "tcp_set_nodelay", "tcp_set_keepalive", "tcp_set_timeout", "socket_set_reuseaddr",
            "socket_set_recv_buffer", "socket_set_send_buffer", "udp_set_broadcast",
            "udp_set_ttl", "close", "udp_bind", "udp_connect", "udp_send",
            "udp_recv", "udp_send_to", "udp_recv_from", "lookup_host",
            "tls_connect", "tls_wrap", "tls_read", "tls_write", "tls_close"
        };
        for (const char* n : names)
            if (name == n) return moduleMember("net", name);
        panicHere("socket has no member '" + name + "'");
    }

    if (mod == "crypto") {
        auto asBytes = [](const std::string& s) {
            Value out = Value::str(s); out.k = VK::Bytes; return out;
        };
        auto inputOf = [](const Value& v) {
            return v.k == VK::Str ? v.s : bytesData(v);
        };
        auto digestName = [](const std::string& algorithm) -> const EVP_MD* {
            if (algorithm == "md5") return EVP_md5();
            if (algorithm == "sha1") return EVP_sha1();
            if (algorithm == "sha224") return EVP_sha224();
            if (algorithm == "sha256") return EVP_sha256();
            if (algorithm == "sha384") return EVP_sha384();
            if (algorithm == "sha512") return EVP_sha512();
            if (algorithm == "sha3-224" || algorithm == "sha3_224") return EVP_sha3_224();
            if (algorithm == "sha3-256" || algorithm == "sha3_256") return EVP_sha3_256();
            if (algorithm == "sha3-384" || algorithm == "sha3_384") return EVP_sha3_384();
            if (algorithm == "sha3-512" || algorithm == "sha3_512") return EVP_sha3_512();
            if (algorithm == "blake2b" || algorithm == "blake2b512") return EVP_blake2b512();
            if (algorithm == "blake2s" || algorithm == "blake2s256") return EVP_blake2s256();
            return nullptr;
        };
        if (name == "rsa_generate")
            return biFn({"bits"}, [](std::vector<Value>& a) -> Value {
                int64_t bits = a.empty() ? 0 : a[0].i;
                if (bits < 512 || bits > 16384 || (bits & 1) != 0)
                    panicHere("crypto.rsa_generate: bits must be an even value between 512 and 16384");
                EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
                EVP_PKEY* key = nullptr;
                bool ok = ctx && EVP_PKEY_keygen_init(ctx) == 1 &&
                    EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, (int)bits) == 1 &&
                    EVP_PKEY_keygen(ctx, &key) == 1;
                if (ctx) EVP_PKEY_CTX_free(ctx);
                if (!ok || !key) {
                    if (key) EVP_PKEY_free(key);
                    panicHere("crypto.rsa_generate: key generation failed");
                }
                BIGNUM *n = nullptr, *e = nullptr, *d = nullptr;
                ok = EVP_PKEY_get_bn_param(key, "n", &n) == 1 &&
                     EVP_PKEY_get_bn_param(key, "e", &e) == 1 &&
                     EVP_PKEY_get_bn_param(key, "d", &d) == 1;
                if (!ok || !n || !e || !d) {
                    if (n) BN_free(n);
                    if (e) BN_free(e);
                    if (d) BN_free(d);
                    EVP_PKEY_free(key);
                    panicHere("crypto.rsa_generate: private parameters unavailable");
                }
                auto decimal = [](const BIGNUM* value) -> std::string {
                    char* text = BN_bn2dec(value);
                    if (!text) panicHere("crypto.rsa_generate: parameter conversion failed");
                    std::string out(text);
                    OPENSSL_free(text);
                    return out;
                };
                Value out = Value::dict();
                out.map->emplace_back(Value::str("n"), Value::str(decimal(n)));
                out.map->emplace_back(Value::str("e"), Value::str(decimal(e)));
                out.map->emplace_back(Value::str("d"), Value::str(decimal(d)));
                out.map->emplace_back(Value::str("bits"), Value::integer(bits));
                BN_free(n); BN_free(e); BN_free(d); EVP_PKEY_free(key);
                return out;
            });
        if (name == "digest" || name == "hexdigest")
            return biFn({"algorithm", "data"}, [name, asBytes, inputOf, digestName](std::vector<Value>& a) -> Value {
                const EVP_MD* md = digestName(toStr(a[0]));
                if (!md) panicHere("crypto: unsupported digest algorithm");
                std::string input = a.size() > 1 ? inputOf(a[1]) : "";
                unsigned char out[EVP_MAX_MD_SIZE];
                unsigned int n = 0;
                if (EVP_Digest(input.data(), input.size(), out, &n, md, nullptr) != 1)
                    panicHere("crypto: digest failed");
                std::string raw(reinterpret_cast<char*>(out), n);
                if (name == "digest") return asBytes(raw);
                static const char* hex = "0123456789abcdef";
                std::string text;
                text.reserve(n * 2);
                for (unsigned int i = 0; i < n; ++i) {
                    text.push_back(hex[out[i] >> 4]); text.push_back(hex[out[i] & 15]);
                }
                return Value::str(std::move(text));
            });
        if (digestName(name) != nullptr)
            return biFn({"data"}, [name, asBytes, inputOf, digestName](std::vector<Value>& a) -> Value {
                const EVP_MD* md = digestName(name);
                std::string input = a.empty() ? "" : inputOf(a[0]);
                unsigned char out[EVP_MAX_MD_SIZE];
                unsigned int n = 0;
                if (EVP_Digest(input.data(), input.size(), out, &n, md, nullptr) != 1)
                    panicHere("crypto: digest failed");
                static const char* hex = "0123456789abcdef";
                std::string text;
                text.reserve(n * 2);
                for (unsigned int i = 0; i < n; ++i) {
                    text.push_back(hex[out[i] >> 4]); text.push_back(hex[out[i] & 15]);
                }
                return Value::str(std::move(text));
            });
        if (name == "chacha20_poly1305_encrypt")
            return biFn({"key", "nonce", "data", "aad"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string key = a.size() > 0 ? inputOf(a[0]) : "";
                std::string nonce = a.size() > 1 ? inputOf(a[1]) : "";
                std::string data = a.size() > 2 ? inputOf(a[2]) : "";
                std::string aad = a.size() > 3 ? inputOf(a[3]) : "";
                if (key.size() != 32 || nonce.size() != 12)
                    panicHere("crypto.chacha20_poly1305_encrypt: key must be 32 bytes and nonce 12 bytes");
                EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
                if (!ctx) panicHere("crypto: cipher context allocation failed");
                int len = 0, total = 0;
                std::string out(data.size() + 16, '\0');
                unsigned char tag[16];
                bool ok = EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1 &&
                    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, (int)nonce.size(), nullptr) == 1 &&
                    EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                        reinterpret_cast<const unsigned char*>(key.data()),
                        reinterpret_cast<const unsigned char*>(nonce.data())) == 1;
                if (ok && !aad.empty())
                    ok = EVP_EncryptUpdate(ctx, nullptr, &len,
                        reinterpret_cast<const unsigned char*>(aad.data()), (int)aad.size()) == 1;
                if (ok)
                    ok = EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                        reinterpret_cast<const unsigned char*>(data.data()), (int)data.size()) == 1;
                total = len;
                if (ok) ok = EVP_EncryptFinal_ex(ctx,
                    reinterpret_cast<unsigned char*>(out.data()) + total, &len) == 1;
                total += len;
                if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, tag) == 1;
                EVP_CIPHER_CTX_free(ctx);
                if (!ok) panicHere("crypto.chacha20_poly1305_encrypt: encryption failed");
                out.resize((size_t)total);
                out.append(reinterpret_cast<const char*>(tag), sizeof(tag));
                return asBytes(out);
            });
        if (name == "chacha20_poly1305_decrypt")
            return biFn({"key", "nonce", "data", "aad"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string key = a.size() > 0 ? inputOf(a[0]) : "";
                std::string nonce = a.size() > 1 ? inputOf(a[1]) : "";
                std::string sealed = a.size() > 2 ? inputOf(a[2]) : "";
                std::string aad = a.size() > 3 ? inputOf(a[3]) : "";
                if (key.size() != 32 || nonce.size() != 12 || sealed.size() < 16)
                    panicHere("crypto.chacha20_poly1305_decrypt: invalid key, nonce, or ciphertext");
                size_t cipherSize = sealed.size() - 16;
                EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
                if (!ctx) panicHere("crypto: cipher context allocation failed");
                int len = 0, total = 0;
                std::string out(cipherSize, '\0');
                bool ok = EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1 &&
                    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, (int)nonce.size(), nullptr) == 1 &&
                    EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                        reinterpret_cast<const unsigned char*>(key.data()),
                        reinterpret_cast<const unsigned char*>(nonce.data())) == 1;
                if (ok && !aad.empty())
                    ok = EVP_DecryptUpdate(ctx, nullptr, &len,
                        reinterpret_cast<const unsigned char*>(aad.data()), (int)aad.size()) == 1;
                if (ok)
                    ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                        reinterpret_cast<const unsigned char*>(sealed.data()), (int)cipherSize) == 1;
                total = len;
                if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16,
                    const_cast<char*>(sealed.data() + cipherSize)) == 1;
                if (ok) ok = EVP_DecryptFinal_ex(ctx,
                    reinterpret_cast<unsigned char*>(out.data()) + total, &len) == 1;
                total += len;
                EVP_CIPHER_CTX_free(ctx);
                if (!ok) panicHere("crypto.chacha20_poly1305_decrypt: authentication failed");
                out.resize((size_t)total);
                return asBytes(out);
            });
        if (name == "aes_gcm_encrypt")
            return biFn({"key", "nonce", "data", "aad"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string key = a.size() > 0 ? inputOf(a[0]) : "";
                std::string nonce = a.size() > 1 ? inputOf(a[1]) : "";
                std::string data = a.size() > 2 ? inputOf(a[2]) : "";
                std::string aad = a.size() > 3 ? inputOf(a[3]) : "";
                const EVP_CIPHER* cipher = key.size() == 16 ? EVP_aes_128_gcm()
                    : key.size() == 24 ? EVP_aes_192_gcm()
                    : key.size() == 32 ? EVP_aes_256_gcm() : nullptr;
                if (!cipher || nonce.size() != 12)
                    panicHere("crypto.aes_gcm_encrypt: key must be 16, 24, or 32 bytes and nonce 12 bytes");
                EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
                if (!ctx) panicHere("crypto: cipher context allocation failed");
                int len = 0, total = 0;
                std::string out(data.size(), '\0');
                unsigned char tag[16];
                bool ok = EVP_EncryptInit_ex(ctx, cipher, nullptr, nullptr, nullptr) == 1 &&
                    EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                        reinterpret_cast<const unsigned char*>(key.data()),
                        reinterpret_cast<const unsigned char*>(nonce.data())) == 1;
                if (ok && !aad.empty())
                    ok = EVP_EncryptUpdate(ctx, nullptr, &len,
                        reinterpret_cast<const unsigned char*>(aad.data()), (int)aad.size()) == 1;
                if (ok)
                    ok = EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                        reinterpret_cast<const unsigned char*>(data.data()), (int)data.size()) == 1;
                total = len;
                if (ok) ok = EVP_EncryptFinal_ex(ctx,
                    reinterpret_cast<unsigned char*>(out.data()) + total, &len) == 1;
                total += len;
                if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, tag) == 1;
                EVP_CIPHER_CTX_free(ctx);
                if (!ok) panicHere("crypto.aes_gcm_encrypt: encryption failed");
                out.resize((size_t)total);
                out.append(reinterpret_cast<const char*>(tag), sizeof(tag));
                return asBytes(out);
            });
        if (name == "aes_gcm_decrypt")
            return biFn({"key", "nonce", "data", "aad"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string key = a.size() > 0 ? inputOf(a[0]) : "";
                std::string nonce = a.size() > 1 ? inputOf(a[1]) : "";
                std::string sealed = a.size() > 2 ? inputOf(a[2]) : "";
                std::string aad = a.size() > 3 ? inputOf(a[3]) : "";
                const EVP_CIPHER* cipher = key.size() == 16 ? EVP_aes_128_gcm()
                    : key.size() == 24 ? EVP_aes_192_gcm()
                    : key.size() == 32 ? EVP_aes_256_gcm() : nullptr;
                if (!cipher || nonce.size() != 12 || sealed.size() < 16)
                    panicHere("crypto.aes_gcm_decrypt: invalid key, nonce, or ciphertext");
                size_t cipherSize = sealed.size() - 16;
                EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
                if (!ctx) panicHere("crypto: cipher context allocation failed");
                int len = 0, total = 0;
                std::string out(cipherSize, '\0');
                bool ok = EVP_DecryptInit_ex(ctx, cipher, nullptr, nullptr, nullptr) == 1 &&
                    EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                        reinterpret_cast<const unsigned char*>(key.data()),
                        reinterpret_cast<const unsigned char*>(nonce.data())) == 1;
                if (ok && !aad.empty())
                    ok = EVP_DecryptUpdate(ctx, nullptr, &len,
                        reinterpret_cast<const unsigned char*>(aad.data()), (int)aad.size()) == 1;
                if (ok)
                    ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                        reinterpret_cast<const unsigned char*>(sealed.data()), (int)cipherSize) == 1;
                total = len;
                if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16,
                    const_cast<char*>(sealed.data() + cipherSize)) == 1;
                if (ok) ok = EVP_DecryptFinal_ex(ctx,
                    reinterpret_cast<unsigned char*>(out.data()) + total, &len) == 1;
                total += len;
                EVP_CIPHER_CTX_free(ctx);
                if (!ok) panicHere("crypto.aes_gcm_decrypt: authentication failed");
                out.resize((size_t)total);
                return asBytes(out);
            });
        if (name == "ed25519_public_key")
            return biFn({"private_key"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string privateKey = a.empty() ? "" : inputOf(a[0]);
                if (privateKey.size() != 32) panicHere("crypto.ed25519_public_key: private key must be 32 bytes");
                EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                    reinterpret_cast<const unsigned char*>(privateKey.data()), privateKey.size());
                if (!key) panicHere("crypto.ed25519_public_key: invalid private key");
                unsigned char publicKey[32]; size_t n = sizeof(publicKey);
                int ok = EVP_PKEY_get_raw_public_key(key, publicKey, &n);
                EVP_PKEY_free(key);
                if (ok != 1 || n != sizeof(publicKey)) panicHere("crypto.ed25519_public_key: derivation failed");
                return asBytes(std::string(reinterpret_cast<char*>(publicKey), n));
            });
        if (name == "ed25519_sign")
            return biFn({"private_key", "data"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string privateKey = a.empty() ? "" : inputOf(a[0]);
                std::string data = a.size() > 1 ? inputOf(a[1]) : "";
                if (privateKey.size() != 32) panicHere("crypto.ed25519_sign: private key must be 32 bytes");
                EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                    reinterpret_cast<const unsigned char*>(privateKey.data()), privateKey.size());
                EVP_MD_CTX* ctx = EVP_MD_CTX_new(); size_t n = 64; unsigned char signature[64];
                int ok = key && ctx && EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
                    EVP_DigestSign(ctx, signature, &n,
                        reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1;
                if (ctx) EVP_MD_CTX_free(ctx); if (key) EVP_PKEY_free(key);
                if (!ok || n != 64) panicHere("crypto.ed25519_sign: signing failed");
                return asBytes(std::string(reinterpret_cast<char*>(signature), n));
            });
        if (name == "ed25519_verify")
            return biFn({"public_key", "data", "signature"}, [inputOf](std::vector<Value>& a) -> Value {
                std::string publicKey = a.empty() ? "" : inputOf(a[0]);
                std::string data = a.size() > 1 ? inputOf(a[1]) : "";
                std::string signature = a.size() > 2 ? inputOf(a[2]) : "";
                if (publicKey.size() != 32 || signature.size() != 64) return Value::boolean(false);
                EVP_PKEY* key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
                    reinterpret_cast<const unsigned char*>(publicKey.data()), publicKey.size());
                EVP_MD_CTX* ctx = EVP_MD_CTX_new();
                int ok = key && ctx && EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
                    EVP_DigestVerify(ctx, reinterpret_cast<const unsigned char*>(signature.data()), signature.size(),
                        reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1;
                if (ctx) EVP_MD_CTX_free(ctx); if (key) EVP_PKEY_free(key);
                return Value::boolean(ok);
            });
        if (name == "hmac")
            return biFn({"algorithm", "key", "data"}, [asBytes, inputOf, digestName](std::vector<Value>& a) -> Value {
                const EVP_MD* md = digestName(toStr(a[0]));
                if (!md) panicHere("crypto.hmac: unsupported digest algorithm");
                std::string key = a.size() > 1 ? inputOf(a[1]) : "";
                std::string data = a.size() > 2 ? inputOf(a[2]) : "";
                unsigned char out[EVP_MAX_MD_SIZE];
                unsigned int n = 0;
                if (!HMAC(md, key.data(), (int)key.size(),
                          reinterpret_cast<const unsigned char*>(data.data()), data.size(),
                          out, &n))
                    panicHere("crypto: HMAC failed");
                return asBytes(std::string(reinterpret_cast<char*>(out), n));
            });
        if (name == "random_bytes")
            return biFn({"count"}, [asBytes](std::vector<Value>& a) -> Value {
                int64_t count = a.empty() ? 0 : a[0].i;
                if (count < 0 || count > 16 * 1024 * 1024)
                    panicHere("crypto.random_bytes: count out of range");
                std::string out((size_t)count, '\0');
                if (count && RAND_bytes(reinterpret_cast<unsigned char*>(out.data()), (int)count) != 1)
                    panicHere("crypto.random_bytes: system RNG failed");
                return asBytes(out);
            });
        if (name == "constant_time_eq")
            return biFn({"left", "right"}, [inputOf](std::vector<Value>& a) -> Value {
                std::string left = a.empty() ? "" : inputOf(a[0]);
                std::string right = a.size() > 1 ? inputOf(a[1]) : "";
                if (left.size() != right.size()) return Value::boolean(false);
                return Value::boolean(CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0);
            });
        panicHere("crypto has no member '" + name + "'");
    }

    if (mod == "compress") {
        auto inputOf = [](const Value& v) {
            return v.k == VK::Str ? v.s : bytesData(v);
        };
        auto asBytes = [](std::string s) {
            Value out = Value::str(std::move(s)); out.k = VK::Bytes; return out;
        };
        if (name == "deflate")
            return biFn({"data", "level"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string input = a.empty() ? "" : inputOf(a[0]);
                int level = 6;
                if (a.size() > 1 && a[1].k == VK::Int) level = (int)a[1].i;
                else if (a.size() > 1 && a[1].k == VK::Float) level = (int)a[1].d;
                if (level < Z_NO_COMPRESSION || level > Z_BEST_COMPRESSION)
                    panicHere("compress.deflate: level must be between 0 and 9");
                uLongf cap = compressBound((uLong)input.size());
                std::string output((size_t)cap, '\0');
                uLongf actual = cap;
                int rc = compress2(reinterpret_cast<Bytef*>(output.data()), &actual,
                                    reinterpret_cast<const Bytef*>(input.data()),
                                    (uLong)input.size(), level);
                if (rc != Z_OK) panicHere("compress.deflate failed");
                output.resize((size_t)actual);
                return asBytes(std::move(output));
            });
        if (name == "inflate")
            return biFn({"data", "size"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string input = a.empty() ? "" : inputOf(a[0]);
                size_t cap = a.size() > 1 && a[1].k == VK::Int && a[1].i > 0
                    ? (size_t)a[1].i : std::max<size_t>(256, input.size() * 4);
                if (cap > 64 * 1024 * 1024) panicHere("compress.inflate: output too large");
                for (;;) {
                    std::string output(cap, '\0');
                    uLongf actual = (uLongf)cap;
                    int rc = uncompress(reinterpret_cast<Bytef*>(output.data()), &actual,
                                        reinterpret_cast<const Bytef*>(input.data()),
                                        (uLong)input.size());
                    if (rc == Z_OK) {
                        output.resize((size_t)actual);
                        return asBytes(std::move(output));
                    }
                    if (rc != Z_BUF_ERROR || cap >= 64 * 1024 * 1024)
                        panicHere("compress.inflate failed: invalid or truncated data");
                    cap = std::min<size_t>(cap * 2, 64 * 1024 * 1024);
                }
            });
        if (name == "raw_deflate")
            return biFn({"data", "level"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string input = a.empty() ? "" : inputOf(a[0]);
                int level = a.size() > 1 && a[1].k == VK::Int ? (int)a[1].i : 6;
                if (level < 0 || level > 9) panicHere("compress.raw_deflate: bad level");
                z_stream s{};
                if (deflateInit2(&s, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
                    panicHere("compress.raw_deflate: initialization failed");
                size_t cap = std::max<size_t>(256, (size_t)compressBound((uLong)input.size()));
                std::string out(cap, '\0');
                s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
                s.avail_in = (uInt)input.size();
                int rc;
                do {
                    size_t used = s.total_out;
                    if (used == out.size()) out.resize(out.size() * 2);
                    s.next_out = reinterpret_cast<Bytef*>(out.data() + used);
                    s.avail_out = (uInt)(out.size() - used);
                    rc = deflate(&s, Z_FINISH);
                } while (rc == Z_OK);
                if (rc != Z_STREAM_END) { deflateEnd(&s); panicHere("compress.raw_deflate failed"); }
                out.resize((size_t)s.total_out);
                deflateEnd(&s);
                return asBytes(std::move(out));
            });
        if (name == "raw_inflate")
            return biFn({"data", "size"}, [inputOf, asBytes](std::vector<Value>& a) -> Value {
                std::string input = a.empty() ? "" : inputOf(a[0]);
                size_t cap = a.size() > 1 && a[1].k == VK::Int && a[1].i > 0
                    ? (size_t)a[1].i : std::max<size_t>(256, input.size() * 4);
                z_stream s{};
                if (inflateInit2(&s, -15) != Z_OK) panicHere("compress.raw_inflate: initialization failed");
                s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
                s.avail_in = (uInt)input.size();
                std::string out(cap, '\0');
                for (;;) {
                    size_t used = s.total_out;
                    s.next_out = reinterpret_cast<Bytef*>(out.data() + used);
                    s.avail_out = (uInt)(out.size() - used);
                    int rc = inflate(&s, Z_FINISH);
                    if (rc == Z_STREAM_END) {
                        out.resize((size_t)s.total_out); inflateEnd(&s); return asBytes(std::move(out));
                    }
                    if (rc != Z_BUF_ERROR && rc != Z_OK) break;
                    if (cap >= 64 * 1024 * 1024) break;
                    cap = std::min<size_t>(cap * 2, 64 * 1024 * 1024);
                    out.resize(cap);
                }
                inflateEnd(&s); panicHere("compress.raw_inflate failed: invalid or truncated data");
            });
        if (name == "crc32")
            return biFn({"data"}, [inputOf](std::vector<Value>& a) -> Value {
                std::string input = a.empty() ? "" : inputOf(a[0]);
                return Value::integer((int64_t)crc32(0,
                    reinterpret_cast<const Bytef*>(input.data()), (uInt)input.size()));
            });
        panicHere("compress has no member '" + name + "'");
    }

    if (mod == "sqlite") {
        if (name == "connect")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::string path = a.empty() ? ":memory:" : toStr(a[0]);
                sqlite3* db = nullptr;
                int rc = sqlite3_open(path.c_str(), &db);
                if (rc != SQLITE_OK) {
                    std::string msg = db ? sqlite3_errmsg(db) : "unable to open database";
                    if (db) sqlite3_close(db);
                    panicHere("sqlite.connect: " + msg);
                }
                Value out;
                out.k = VK::Sqlite;
                out.sqlite = std::make_shared<SqliteImpl>();
                out.sqlite->db = db;
                return out;
            });
        panicHere("sqlite has no member '" + name + "'");
    }

    if (mod == "console" || mod == "keyboard") {
        if (name == "is_tty")
            return biFn({"stream"}, [](std::vector<Value>& a) -> Value {
#ifdef _WIN32
                return Value::boolean(false);
#else
                int fd = a.size() > 0 && a[0].k == VK::Int ? (int)a[0].i : STDIN_FILENO;
                return Value::boolean(::isatty(fd) == 1);
#endif
            });
        if (name == "write")
            return biFn({"text"}, [](std::vector<Value>& a) -> Value {
                std::cout << (a.empty() ? "" : toStr(a[0])) << std::flush;
                return Value::none();
            });
        if (name == "read_line")
            return biFn({"prompt"}, [](std::vector<Value>& a) -> Value {
                if (!a.empty()) std::cout << toStr(a[0]) << std::flush;
                std::string line;
                if (!std::getline(std::cin, line)) return Value::none();
                return Value::str(std::move(line));
            });
        if (name == "term_size")
            return biFn({}, [](std::vector<Value>&) -> Value {
#ifdef _WIN32
                return Value::tuple({Value::integer(0), Value::integer(0)});
#else
                struct winsize ws{};
                if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0)
                    return Value::tuple({Value::integer(0), Value::integer(0)});
                return Value::tuple({Value::integer(ws.ws_col), Value::integer(ws.ws_row)});
#endif
            });
        if (name == "raw_mode")
            return biFn({"on"}, [](std::vector<Value>& a) -> Value {
#ifdef _WIN32
                (void)a; return Value::boolean(false);
#else
                static struct termios saved{};
                static bool active = false;
                bool on = !a.empty() && a[0].k == VK::Bool && a[0].b;
                if (on && !active) {
                    if (tcgetattr(STDIN_FILENO, &saved) != 0) panicHere("console.raw_mode: tcgetattr failed");
                    struct termios raw = saved;
                    cfmakeraw(&raw);
                    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) panicHere("console.raw_mode: tcsetattr failed");
                    active = true;
                } else if (!on && active) {
                    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
                    active = false;
                }
                return Value::boolean(active);
#endif
            });
        if (name == "get_key")
            return biFn({}, [](std::vector<Value>&) -> Value {
#ifdef _WIN32
                int c = std::getchar(); return c == EOF ? Value::none() : Value::str(std::string(1, (char)c));
#else
                char c = 0;
                if (::read(STDIN_FILENO, &c, 1) != 1) return Value::none();
                if (c != '\033') return Value::str(std::string(1, c));
                char seq[2]{};
                if (::read(STDIN_FILENO, seq, 2) == 2 && seq[0] == '[') {
                    if (seq[1] == 'A') return Value::str("UP");
                    if (seq[1] == 'B') return Value::str("DOWN");
                    if (seq[1] == 'C') return Value::str("RIGHT");
                    if (seq[1] == 'D') return Value::str("LEFT");
                }
                return Value::str("ESC");
#endif
            });
        if (name == "read_password")
            return biFn({"prompt"}, [](std::vector<Value>& a) -> Value {
                if (!a.empty()) std::cout << toStr(a[0]) << std::flush;
#ifdef _WIN32
                std::string line; std::getline(std::cin, line); std::cout << '\n'; return Value::str(std::move(line));
#else
                struct termios old{};
                if (tcgetattr(STDIN_FILENO, &old) != 0) panicHere("console.read_password: tcgetattr failed");
                struct termios hidden = old; hidden.c_lflag &= ~ECHO;
                tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden);
                std::string line; std::getline(std::cin, line);
                tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
                std::cout << '\n'; return Value::str(std::move(line));
#endif
            });
        panicHere(mod + " has no member '" + name + "'");
    }

    if (mod == "process" &&
        (name == "run" || name == "spawn" || name == "wait" ||
         name == "try_wait" || name == "kill"))
        return moduleMember("os", name);

    if (mod == "os") {
        if (name == "execv")
            return biFn({"argv", "stdin", "timeout"}, [](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k != VK::List || !a[0].vec)
                    panicHere("os.execv: argv must be a list of strings");
                std::vector<std::string> argv;
                for (const auto& item : *a[0].vec) {
                    if (item.k != VK::Str && item.k != VK::Ptr)
                        panicHere("os.execv: argv must be a list of strings");
                    argv.push_back(item.k == VK::Ptr ? item.s : item.s);
                }
                std::string input = a.size() > 1 && a[1].k != VK::None
                    ? toStr(a[1]) : "";
                int64_t timeout = a.size() > 2 && a[2].k == VK::Int ? a[2].i : 0;
                return execProcess(argv, input, timeout);
            });
        if (name == "exit")
            return biFn({"code"}, [](std::vector<Value>& a) -> Value {
                std::exit(a[0].k == VK::Int ? (int)a[0].i : 0);
            });
        if (name == "args") {
            Value list = Value::list();
            for (const std::string& a : argv_) list.vec->push_back(Value::str(a));
            return biFn({}, [list](std::vector<Value>&) -> Value {
                return list;
            });
        }
        if (name == "getenv")
            return biFn({"name"}, [](std::vector<Value>& a) -> Value {
                const char* v = envGet(toStr(a[0]).c_str());
                return v ? Value::str(v) : Value::none();
            });
        if (name == "setenv")
            return biFn({"name", "value"}, [](std::vector<Value>& a) -> Value {
                std::string key = toStr(a[0]);
                std::string value = a.size() > 1 ? toStr(a[1]) : "";
#ifdef _WIN32
                if (_putenv_s(key.c_str(), value.c_str()) != 0)
                    panicHere("setenv failed for '" + key + "'");
#else
                if (::setenv(key.c_str(), value.c_str(), 1) != 0)
                    panicHere("setenv '" + key + "': " + std::strerror(errno));
#endif
                return Value::none();
            });
        if (name == "unsetenv")
            return biFn({"name"}, [](std::vector<Value>& a) -> Value {
                std::string key = toStr(a[0]);
#ifdef _WIN32
                if (_putenv_s(key.c_str(), "") != 0)
                    panicHere("unsetenv failed for '" + key + "'");
#else
                if (::unsetenv(key.c_str()) != 0)
                    panicHere("unsetenv '" + key + "': " + std::strerror(errno));
#endif
                return Value::none();
            });
        if (name == "cwd")
            return biFn({}, [](std::vector<Value>&) -> Value {
                std::error_code ec;
                auto p = std::filesystem::current_path(ec);
                if (ec) panicHere("cwd: " + ec.message());
                return Value::str(p.string());
            });
        if (name == "chdir")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                std::filesystem::current_path(toStr(a[0]), ec);
                if (ec) panicHere("chdir: " + ec.message());
                return Value::none();
            });
        if (name == "home")
            return biFn({}, [](std::vector<Value>&) -> Value {
                const char* h = envGet("HOME");
#ifdef _WIN32
                if (!h) h = envGet("USERPROFILE");
#endif
                return h ? Value::str(h) : Value::none();
            });
        if (name == "tmpdir")
            return biFn({}, [](std::vector<Value>&) -> Value {
                std::error_code ec;
                auto p = std::filesystem::temp_directory_path(ec);
                if (ec) panicHere("tmpdir: " + ec.message());
                return Value::str(p.string());
            });
        if (name == "getpid")
            return biFn({}, [](std::vector<Value>&) -> Value {
#ifdef _WIN32
                return Value::integer((int64_t)::GetCurrentProcessId());
#else
                return Value::integer((int64_t)::getpid());
#endif
            });
        if (name == "cpu_count")
            return biFn({}, [](std::vector<Value>&) -> Value {
                unsigned n = std::thread::hardware_concurrency();
                return Value::integer(n ? (int64_t)n : 1);
            });
        if (name == "disk_usage")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                auto info = std::filesystem::space(toStr(a[0]), ec);
                if (ec) panicHere("disk_usage '" + toStr(a[0]) + "': " + ec.message());
                Value out = Value::dict();
                dictPutInPlace(out, Value::str("total"), Value::integer((int64_t)info.capacity));
                dictPutInPlace(out, Value::str("free"), Value::integer((int64_t)info.free));
                dictPutInPlace(out, Value::str("available"), Value::integer((int64_t)info.available));
                dictPutInPlace(out, Value::str("used"), Value::integer((int64_t)(info.capacity - info.free)));
                return out;
            });
        if (name == "memory_info")
            return biFn({}, [](std::vector<Value>&) -> Value {
                uint64_t total = 0, available = 0, freeMem = 0;
#ifdef _WIN32
                MEMORYSTATUSEX status{};
                status.dwLength = sizeof(status);
                if (GlobalMemoryStatusEx(&status)) {
                    total = status.ullTotalPhys;
                    available = status.ullAvailPhys;
                    freeMem = available;
                }
#else
                std::ifstream mem("/proc/meminfo");
                std::string key;
                uint64_t value = 0;
                std::string unit;
                while (mem >> key >> value >> unit) {
                    if (key == "MemTotal:") total = value * 1024;
                    else if (key == "MemAvailable:") available = value * 1024;
                    else if (key == "MemFree:") freeMem = value * 1024;
                }
                if (!available) available = freeMem;
#endif
                Value out = Value::dict();
                dictPutInPlace(out, Value::str("total"), Value::integer((int64_t)total));
                dictPutInPlace(out, Value::str("available"), Value::integer((int64_t)available));
                dictPutInPlace(out, Value::str("free"), Value::integer((int64_t)freeMem));
                dictPutInPlace(out, Value::str("used"), Value::integer((int64_t)(total > available ? total - available : 0)));
                return out;
            });
        if (name == "uptime")
            return biFn({}, [](std::vector<Value>&) -> Value {
                double seconds = 0.0;
#ifdef _WIN32
                seconds = static_cast<double>(GetTickCount64()) / 1000.0;
#else
                std::ifstream up("/proc/uptime");
                up >> seconds;
#endif
                return Value::floating(seconds);
            });
        if (name == "cpu_percent")
            return biFn({"interval_ms"}, [](std::vector<Value>& a) -> Value {
#ifndef _WIN32
                auto sample = []() -> std::pair<uint64_t, uint64_t> {
                    std::ifstream stat("/proc/stat");
                    std::string cpu;
                    uint64_t user = 0, nice = 0, system = 0, idle = 0, wait = 0;
                    stat >> cpu >> user >> nice >> system >> idle >> wait;
                    return {user + nice + system + idle + wait, idle + wait};
                };
                auto first = sample();
                int64_t ms = a.empty() ? 0 : static_cast<int64_t>(a[0].k == VK::Float ? a[0].d : a[0].i);
                if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                auto second = sample();
                uint64_t total = second.first - first.first;
                uint64_t idle = second.second - first.second;
                return Value::floating(total ? 100.0 * static_cast<double>(total - idle) / static_cast<double>(total) : 0.0);
#else
                (void)a;
                return Value::floating(0.0);
#endif
            });
        if (name == "hostname")
            return biFn({}, [](std::vector<Value>&) -> Value {
                char buf[256] = {};
#ifdef _WIN32
                return Value::str("localhost");
#else
                if (::gethostname(buf, sizeof(buf) - 1) != 0)
                    panicHere("hostname: " + std::string(std::strerror(errno)));
                return Value::str(buf);
#endif
            });
        if (name == "environ")
            return biFn({}, [](std::vector<Value>&) -> Value {
                Value out = Value::dict();
#ifndef _WIN32
                for (char **p = ::environ; p && *p; ++p) {
                    std::string entry(*p);
                    size_t eq = entry.find('=');
                    if (eq != std::string::npos)
                        dictPutInPlace(out, Value::str(entry.substr(0, eq)),
                                       Value::str(entry.substr(eq + 1)));
                }
#endif
                return out;
            });
        if (name == "mkdir" || name == "mkdir_all")
            return biFn({"path"}, [name](std::vector<Value>& a) -> Value {
                std::error_code ec;
                bool ok = name == "mkdir_all"
                    ? std::filesystem::create_directories(toStr(a[0]), ec)
                    : std::filesystem::create_directory(toStr(a[0]), ec);
                if (ec) panicHere(name + " '" + toStr(a[0]) + "': " + ec.message());
                return Value::boolean(ok || std::filesystem::exists(toStr(a[0])));
            });
        if (name == "rmdir")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                bool ok = std::filesystem::remove(toStr(a[0]), ec);
                if (ec) panicHere("rmdir '" + toStr(a[0]) + "': " + ec.message());
                if (!ok) panicHere("rmdir '" + toStr(a[0]) + "': no such directory");
                return Value::none();
            });
        // ---- filesystem primitives (POWER_PLAN §2.9) -----------------------
        // These are the blocking syscalls. `pat.async.fs` wraps each in an
        // `async fn`, so the call runs on a task thread instead of the caller
        // (the same spawn-blocking shape tokio::fs uses).
        if (name == "read_file" || name == "read_bytes") {
            bool asBytes = name == "read_bytes";
            return biFn({"path"}, [asBytes](std::vector<Value>& a) -> Value {
                std::string path = toStr(a[0]);
                std::ifstream f(path, std::ios::binary);
                if (!f) panicHere("cannot open '" + path + "'");
                std::string data;
                char buf[64 * 1024];
                while (f) {
                    checkTaskCancellation();
                    f.read(buf, sizeof buf);
                    std::streamsize got = f.gcount();
                    if (got > 0) data.append(buf, (size_t)got);
                }
                Value v = Value::str(std::move(data));
                if (asBytes) v.k = VK::Bytes;
                return v;
            });
        }
        if (name == "write_file")
            return biFn({"path", "data"}, [](std::vector<Value>& a) -> Value {
                std::string path = toStr(a[0]);
                std::ofstream f(path, std::ios::binary | std::ios::trunc);
                if (!f) panicHere("cannot write '" + path + "'");
                std::string data = a.size() > 1 && isBuffer(a[1])
                                       ? bytesData(a[1])
                                       : toStr(a.size() > 1 ? a[1] : Value());
                for (size_t at = 0; at < data.size();) {
                    checkTaskCancellation();
                    size_t n = std::min<size_t>(64 * 1024, data.size() - at);
                    f.write(data.data() + at, (std::streamsize)n);
                    at += n;
                }
                f.close();
                return Value::none();
            });
        // Positional whole-file I/O backing `pat.async_io.File` (§2.6).
        if (name == "read_at")
            return biFn({"path", "offset", "len"}, [](std::vector<Value>& a) -> Value {
                std::string path = toStr(a[0]);
                int64_t off = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                int64_t len = a.size() > 2 && a[2].k == VK::Int ? a[2].i : -1;
                std::ifstream f(path, std::ios::binary);
                if (!f) panicHere("cannot open '" + path + "'");
                f.seekg(off);
                std::string data;
                if (len < 0) {
                    char buf[64 * 1024];
                    while (f) {
                        checkTaskCancellation();
                        f.read(buf, sizeof buf);
                        std::streamsize got = f.gcount();
                        if (got > 0) data.append(buf, (size_t)got);
                    }
                } else {
                    int64_t remaining = len;
                    char buf[64 * 1024];
                    while (remaining > 0 && f) {
                        checkTaskCancellation();
                        std::streamsize want = (std::streamsize)
                            std::min<int64_t>(remaining, sizeof buf);
                        f.read(buf, want);
                        std::streamsize got = f.gcount();
                        if (got <= 0) break;
                        data.append(buf, (size_t)got);
                        remaining -= got;
                    }
                }
                Value v = Value::str(std::move(data));
                v.k = VK::Bytes;
                return v;
            });
        if (name == "write_at")
            return biFn({"path", "offset", "data"}, [](std::vector<Value>& a) -> Value {
                std::string path = toStr(a[0]);
                int64_t off = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                std::string data =
                    a.size() > 2 && isBuffer(a[2])
                        ? bytesData(a[2])
                        : toStr(a.size() > 2 ? a[2] : Value());
                std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
                if (!f) {
                    std::ofstream create(path, std::ios::binary);
                    create.close();
                    f.open(path, std::ios::in | std::ios::out | std::ios::binary);
                }
                if (!f) panicHere("cannot write '" + path + "'");
                f.seekp(off);
                for (size_t at = 0; at < data.size();) {
                    checkTaskCancellation();
                    size_t n = std::min<size_t>(64 * 1024, data.size() - at);
                    f.write(data.data() + at, (std::streamsize)n);
                    at += n;
                }
                f.flush();
                if (!f) panicHere("write failed '" + path + "'");
                return Value::integer((int64_t)data.size());
            });
        if (name == "file_size")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                auto sz = std::filesystem::file_size(toStr(a[0]), ec);
                if (ec) panicHere("file_size '" + toStr(a[0]) + "': no such file");
                return Value::integer((int64_t)sz);
            });
        if (name == "copy_file")
            return biFn({"from", "to"}, [](std::vector<Value>& a) -> Value {
                std::string from = toStr(a[0]);
                std::string to = toStr(a[1]);
                std::ifstream input(from, std::ios::binary);
                if (!input) panicHere("copy '" + from + "': cannot open source");
                std::ofstream output(to, std::ios::binary | std::ios::trunc);
                if (!output) panicHere("copy '" + from + "' -> '" + to +
                                       "': cannot open destination");
                int64_t copied = 0;
                char buf[64 * 1024];
                try {
                    while (input) {
                        checkTaskCancellation();
                        input.read(buf, sizeof buf);
                        std::streamsize got = input.gcount();
                        if (got <= 0) break;
                        output.write(buf, got);
                        if (!output)
                            panicHere("copy '" + from + "' -> '" + to +
                                      "': write failed");
                        copied += (int64_t)got;
                    }
                    output.flush();
                    if (!output)
                        panicHere("copy '" + from + "' -> '" + to +
                                  "': flush failed");
                } catch (...) {
                    input.close();
                    output.close();
                    std::error_code cleanup;
                    std::filesystem::remove(to, cleanup);
                    throw;
                }
                return Value::integer(copied);
            });
        if (name == "rename")
            return biFn({"from", "to"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                std::filesystem::rename(toStr(a[0]), toStr(a[1]), ec);
                if (ec) panicHere("rename '" + toStr(a[0]) + "' -> '" +
                                  toStr(a[1]) + "': " + ec.message());
                return Value::none();
            });
        if (name == "remove_file" || name == "remove")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                bool removed = std::filesystem::remove(toStr(a[0]), ec);
                if (ec) panicHere("remove '" + toStr(a[0]) + "': " + ec.message());
                if (!removed) panicHere("remove '" + toStr(a[0]) + "': no such file");
                return Value::none();
            });
        if (name == "create_dir_all")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                std::filesystem::create_directories(toStr(a[0]), ec);
                if (ec) panicHere("create_dir_all '" + toStr(a[0]) + "': " +
                                  ec.message());
                return Value::none();
            });
        if (name == "exists" || name == "exist")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::error_code ec;
                bool ok = std::filesystem::exists(toStr(a[0]), ec);
                return Value::boolean(ok && !ec);
            });
        if (name == "metadata" || name == "stat")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::string path = toStr(a[0]);
                std::error_code ec;
                auto st = std::filesystem::status(path, ec);
                if (ec || st.type() == std::filesystem::file_type::not_found)
                    panicHere("metadata '" + path + "': no such file");
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("is_file"),
                               Value::boolean(std::filesystem::is_regular_file(st)));
                dictPutInPlace(d, Value::str("is_dir"),
                               Value::boolean(std::filesystem::is_directory(st)));
                auto sz = std::filesystem::file_size(path, ec);
                dictPutInPlace(d, Value::str("size"),
                               Value::integer(ec ? 0 : (int64_t)sz));
                auto mt = std::filesystem::last_write_time(path, ec);
                int64_t ms = 0;
                if (!ec) {
                    auto sys = std::chrono::time_point_cast<
                        std::chrono::milliseconds>(
                        mt - decltype(mt)::clock::now() +
                        std::chrono::system_clock::now());
                    ms = (int64_t)sys.time_since_epoch().count();
                }
                dictPutInPlace(d, Value::str("modified_ms"),
                               Value::integer(ms));
                return d;
            });
        if (name == "read_dir" || name == "listdir")
            return biFn({"path"}, [](std::vector<Value>& a) -> Value {
                std::string path = toStr(a[0]);
                std::error_code ec;
                std::filesystem::directory_iterator it(path, ec), end;
                if (ec) panicHere("read_dir '" + path + "': " + ec.message());
                Value out = Value::list();
                for (; it != end; it.increment(ec)) {
                    if (ec) break;
                    out.vec->push_back(Value::str(it->path().filename().string()));
                }
                return out;
            });
        if (name == "is_file" || name == "is_dir")
            return biFn({"path"}, [name](std::vector<Value>& a) -> Value {
                std::error_code ec;
                auto st = std::filesystem::status(toStr(a[0]), ec);
                if (ec) return Value::boolean(false);
                return Value::boolean(name == "is_file"
                    ? std::filesystem::is_regular_file(st)
                    : std::filesystem::is_directory(st));
            });
        // ---- process primitives (POWER_PLAN §2.9) --------------------------
        // `run` blocks to completion and captures output; `spawn` returns a
        // handle (pid + temp paths) for `pat.async.process.Child`.
        if (name == "run")
            return biFn({"argv"}, [](std::vector<Value>& a) -> Value {
                std::vector<std::string> argv;
                if (!a.empty() && a[0].k == VK::List && a[0].vec)
                    for (auto& e : *a[0].vec) argv.push_back(toStr(e));
                else if (!a.empty())
                    argv.push_back(toStr(a[0]));
                return runProcess(argv);
            });
        if (name == "spawn")
            return biFn({"argv", "input"}, [](std::vector<Value>& a) -> Value {
                std::vector<std::string> argv;
                if (!a.empty() && a[0].k == VK::List && a[0].vec)
                    for (auto& e : *a[0].vec) argv.push_back(toStr(e));
                else if (!a.empty())
                    argv.push_back(toStr(a[0]));
                std::string input;
                const std::string* inputPtr = nullptr;
                if (a.size() > 1 && a[1].k != VK::None) {
                    input = a[1].k == VK::Str ? a[1].s : bytesData(a[1]);
                    inputPtr = &input;
                }
                SpawnedProc sp;
                std::string err;
                if (!launchProcess(argv, sp, err, inputPtr)) panicHere(err);
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("pid"), Value::integer(sp.pid));
                dictPutInPlace(d, Value::str("out_path"), Value::str(sp.outPath));
                dictPutInPlace(d, Value::str("err_path"), Value::str(sp.errPath));
                dictPutInPlace(d, Value::str("in_path"), Value::str(sp.inPath));
                return d;
            });
        if (name == "wait")
            return biFn({"pid"}, [](std::vector<Value>& a) -> Value {
                int pid = (!a.empty() && a[0].k == VK::Int) ? (int)a[0].i : -1;
                return Value::integer(waitProcessCancelable(pid));
            });
        if (name == "try_wait")
            return biFn({"pid"}, [](std::vector<Value>& a) -> Value {
                int pid = (!a.empty() && a[0].k == VK::Int) ? (int)a[0].i : -1;
                auto code = tryWaitProcess(pid);
                return code ? Value::integer(*code) : Value::none();
            });
        if (name == "kill")
            return biFn({"pid"}, [](std::vector<Value>& a) -> Value {
#ifndef _WIN32
                if (!a.empty() && a[0].k == VK::Int)
                    ::kill((pid_t)a[0].i, SIGKILL);
#else
                if (!a.empty() && a[0].k == VK::Int) {
                    int pid = static_cast<int>(a[0].i);
                    HANDLE process = processHandleFor(pid);
                    if (process) TerminateProcess(process, 1);
                }
#endif
                return Value::none();
            });
        if (name == "kill_signal")
            return biFn({"pid", "sig"}, [](std::vector<Value>& a) -> Value {
                if (a.empty() || a[0].k != VK::Int) return Value::none();
#ifndef _WIN32
                int signal = SIGTERM;
                std::string name = a.size() > 1 ? toStr(a[1]) : "TERM";
                for (char& c : name) c = (char)std::toupper((unsigned char)c);
                if (name.rfind("SIG", 0) == 0) name.erase(0, 3);
                if (name == "HUP") signal = SIGHUP;
                else if (name == "INT") signal = SIGINT;
                else if (name == "TERM") signal = SIGTERM;
                else if (name == "KILL") signal = SIGKILL;
                else if (name == "USR1") signal = SIGUSR1;
                else if (name == "USR2") signal = SIGUSR2;
                else if (name == "QUIT") signal = SIGQUIT;
                else if (a.size() > 1 && a[1].k == VK::Int) signal = (int)a[1].i;
                ::kill((pid_t)a[0].i, signal);
#else
                int pid = static_cast<int>(a[0].i);
                HANDLE process = processHandleFor(pid);
                if (process) TerminateProcess(process, 1);
#endif
                return Value::none();
            });
        // ---- signal primitives (POWER_PLAN §2.9) ---------------------------
        // `install_ctrl_c` arms a SIGINT handler that only raises a flag;
        // `ctrl_c_pending` polls it, so `pat.async.signal.ctrl_c` can wait
        // cooperatively with a timer instead of blocking a worker.
        if (name == "install_ctrl_c")
            return biFn({}, [](std::vector<Value>&) -> Value {
#ifndef _WIN32
                std::signal(SIGINT, kirnCtrlCHandler);
#endif
                return Value::none();
            });
        if (name == "ctrl_c_pending")
            return biFn({}, [](std::vector<Value>&) -> Value {
                return Value::integer((int64_t)g_ctrlC);
            });
        if (name == "reset_ctrl_c")
            return biFn({}, [](std::vector<Value>&) -> Value {
                g_ctrlC = 0;
                return Value::none();
            });
        panicHere("os has no member '" + name + "'");
    }

    // POWER_PLAN §5.1/5.2: anyhow-style dynamic error. `error` is the import
    // root for `pat.error` (importRootOf gives "error"); the prebound module
    // value is Value::module("error").
    if (mod == "error" || mod == "pat.error") {
        if (name == "msg")
            return biFn({"msg"}, [](std::vector<Value>& a) -> Value {
                return mkError(toStr(a[0]), Value::none(), Value::none());
            });
        if (name == "new")
            return biFn({"e"}, [](std::vector<Value>& a) -> Value {
                return mkError(toStr(a[0]), Value::none(), a[0]);
            });
        if (name == "context")   // error.context(r, c) — same as r.context(c)
            return biFn({"r", "ctx"}, [](std::vector<Value>& a) -> Value {
                return errorWithContext(a[0], toStr(a[1]));
            });
        if (name == "chain")
            return biFn({"e"}, [](std::vector<Value>& a) -> Value {
                std::vector<Value> out;
                const Value* cur = a.empty() ? nullptr : &a[0];
                while (cur && isErrorStruct(cur->typeName)) {
                    out.push_back(Value::str(errorFieldStr(*cur, "msg")));
                    const Value* src = structField(*cur, "source");
                    cur = (src && isErrorStruct(src->typeName)) ? src : nullptr;
                }
                return Value::list(std::move(out));
            });
        if (name == "root_cause")
            return biFn({"e"}, [](std::vector<Value>& a) -> Value {
                if (a.empty()) return Value::none();
                const Value* cur = &a[0];
                while (cur && isErrorStruct(cur->typeName)) {
                    const Value* src = structField(*cur, "source");
                    if (src && isErrorStruct(src->typeName)) { cur = src; continue; }
                    break;
                }
                return (cur && isErrorStruct(cur->typeName)) ? *cur : a[0];
            });
        if (name == "is" || name == "downcast") {
            bool down = (name == "downcast");
            return biFn({"e", "name"}, [down](std::vector<Value>& a) -> Value {
                const Value* e = a.size() > 0 ? &a[0] : nullptr;
                std::string want = a.size() > 1 ? toStr(a[1]) : "";
                // origin's runtime type name must match `want` (dot or plain).
                const Value* origin = e ? structField(*e, "origin") : nullptr;
                if (!origin) return Value::boolean(!down ? false : false);
                std::string tn = typeName(*origin);
                bool match = (tn == want) ||
                             (tn.rfind(want + ".", 0) == 0) ||
                             (want.rfind(tn, 0) == 0);
                if (down) return match ? *origin : Value::none();
                return Value::boolean(match);
            });
        }
        if (name == "source")
            return biFn({"e"}, [this](std::vector<Value>& a) -> Value {
                if (a.empty()) return Value::none();
                return invokeMethod(a[0], "source", {}, {}, globals_, 0, 0,
                                    nullptr);
            });
        if (name == "display")
            return biFn({"e"}, [](std::vector<Value>& a) -> Value {
                return Value::str(a.empty() ? "" : toStr(a[0]));
            });
        if (name == "bail")
            return biFn({"msg"}, [](std::vector<Value>& a) -> Value {
                throw SignalRaise{Value::resultErr(
                    mkError(toStr(a[0]), Value::none(), Value::none()))};
            });
        if (name == "ensure")
            return biFn({"cond", "msg"}, [](std::vector<Value>& a) -> Value {
                if (a.size() < 2 || !truthy(a[0]))
                    throw SignalRaise{Value::resultErr(
                        mkError(toStr(a.size() > 1 ? a[1] : a[0]),
                                Value::none(), Value::none()))};
                return Value::none();
            });
        panicHere("error has no member '" + name + "'");
    }

    // POWER_PLAN §2.7: blocking portable sockets. `pat.async_net` wraps each in
    // an `async fn`; fds are plain Ints, so the stdlib handles are cheap.
    if (mod == "net") {
        if (name == "tcp_bind")
            return biFn({"addr"}, [](std::vector<Value>& a) -> Value {
                std::string bound, err;
                SocketFd fd = bindSocket(toStr(a[0]), SOCK_STREAM, bound, err);
                if (fd == kInvalidSocket) panicHere("tcp_bind: " + err);
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("fd"), Value::integer(fd));
                dictPutInPlace(d, Value::str("addr"), Value::str(bound));
                return d;
            });
        if (name == "tcp_accept")
            return biFn({"fd"}, [](std::vector<Value>& a) -> Value {
                SocketFd lfd = asSocket(a.empty() ? Value() : a[0]);
                waitSocketReady(lfd, POLLIN);
                sockaddr_storage ss{};
                SocketLen sl = sizeof ss;
                SocketFd fd = static_cast<SocketFd>(::accept(
                    static_cast<NativeSocket>(lfd), (sockaddr*)&ss, &sl));
                if (fd == kInvalidSocket)
                    panicHere(std::string("tcp_accept: ") + socketErrorText());
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("fd"), Value::integer(fd));
                dictPutInPlace(d, Value::str("peer"),
                               Value::str(sockAddrStr((sockaddr*)&ss, sl)));
                return d;
            });
        if (name == "tcp_connect")
            return biFn({"addr"}, [](std::vector<Value>& a) -> Value {
                std::string peer, err;
                SocketFd fd = connectSocket(toStr(a[0]), SOCK_STREAM, peer, err);
                if (fd == kInvalidSocket) panicHere("tcp_connect: " + err);
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("fd"), Value::integer(fd));
                dictPutInPlace(d, Value::str("peer"), Value::str(peer));
                return d;
            });
        if (name == "tls_connect")
            return biFn({"addr", "host", "verify", "ca_file"}, [](std::vector<Value>& a) -> Value {
                std::string addr = toStr(a[0]);
                std::string host = a.size() > 1 ? toStr(a[1]) : addr;
                bool verify = a.size() <= 2 || a[2].k != VK::Bool || a[2].b;
                std::string caFile = a.size() > 3 && a[3].k != VK::None ? toStr(a[3]) : "";
                std::string certFile = a.size() > 4 && a[4].k != VK::None ? toStr(a[4]) : "";
                std::string keyFile = a.size() > 5 && a[5].k != VK::None ? toStr(a[5]) : "";
                std::string peer, err;
                SocketFd fd = connectSocket(addr, SOCK_STREAM, peer, err);
                if (fd == kInvalidSocket) panicHere("tls_connect: " + err);
                SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
                if (!ctx) { closeSocket(fd); panicHere(tlsError("tls context")); }
                if (verify) {
                    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
                    bool loaded = caFile.empty()
                        ? SSL_CTX_set_default_verify_paths(ctx) == 1
                        : SSL_CTX_load_verify_locations(ctx, caFile.c_str(), nullptr) == 1;
                    if (!loaded) { SSL_CTX_free(ctx); closeSocket(fd); panicHere(tlsError("tls CA setup")); }
                } else {
                    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
                }
                if (!certFile.empty() || !keyFile.empty()) {
                    if (certFile.empty() || keyFile.empty() ||
                        SSL_CTX_use_certificate_file(ctx, certFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
                        SSL_CTX_use_PrivateKey_file(ctx, keyFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
                        SSL_CTX_check_private_key(ctx) != 1) {
                        SSL_CTX_free(ctx); closeSocket(fd); panicHere(tlsError("tls client certificate"));
                    }
                }
                SSL* ssl = SSL_new(ctx);
                SSL_CTX_free(ctx);
                if (!ssl) { closeSocket(fd); panicHere(tlsError("tls session")); }
                SSL_set_fd(ssl, static_cast<int>(fd));
                if (!host.empty()) {
                    SSL_set_tlsext_host_name(ssl, host.c_str());
                    if (verify && X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), host.c_str(), 0) != 1) {
                        SSL_free(ssl); closeSocket(fd); panicHere(tlsError("tls hostname"));
                    }
                }
                if (SSL_connect(ssl) != 1) {
                    SSL_free(ssl); closeSocket(fd); panicHere(tlsError("tls handshake"));
                }
                {
                    std::lock_guard<std::mutex> lock(g_tlsMutex);
                    g_tlsConnections[fd] = ssl;
                }
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("fd"), Value::integer(fd));
                dictPutInPlace(d, Value::str("peer"), Value::str(peer));
                return d;
            });
        if (name == "tls_wrap")
            return biFn({"fd", "host", "verify", "ca_file", "cert_file", "key_file"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a[0]);
                std::string host = a.size() > 1 ? toStr(a[1]) : "";
                bool verify = a.size() <= 2 || a[2].k != VK::Bool || a[2].b;
                std::string caFile = a.size() > 3 && a[3].k != VK::None ? toStr(a[3]) : "";
                std::string certFile = a.size() > 4 && a[4].k != VK::None ? toStr(a[4]) : "";
                std::string keyFile = a.size() > 5 && a[5].k != VK::None ? toStr(a[5]) : "";
                SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
                if (!ctx) panicHere(tlsError("tls context"));
                if (verify) {
                    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
                    bool loaded = caFile.empty() ? SSL_CTX_set_default_verify_paths(ctx) == 1
                        : SSL_CTX_load_verify_locations(ctx, caFile.c_str(), nullptr) == 1;
                    if (!loaded) { SSL_CTX_free(ctx); panicHere(tlsError("tls CA setup")); }
                } else SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
                if (!certFile.empty() || !keyFile.empty()) {
                    if (certFile.empty() || keyFile.empty() ||
                        SSL_CTX_use_certificate_file(ctx, certFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
                        SSL_CTX_use_PrivateKey_file(ctx, keyFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
                        SSL_CTX_check_private_key(ctx) != 1) {
                        SSL_CTX_free(ctx); panicHere(tlsError("tls client certificate"));
                    }
                }
                SSL* ssl = SSL_new(ctx); SSL_CTX_free(ctx);
                if (!ssl) panicHere(tlsError("tls session"));
                SSL_set_fd(ssl, static_cast<int>(fd));
                if (!host.empty()) {
                    SSL_set_tlsext_host_name(ssl, host.c_str());
                    if (verify && X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), host.c_str(), 0) != 1) {
                        SSL_free(ssl); panicHere(tlsError("tls hostname"));
                    }
                }
                if (SSL_connect(ssl) != 1) { SSL_free(ssl); panicHere(tlsError("tls handshake")); }
                {
                    std::lock_guard<std::mutex> lock(g_tlsMutex);
                    g_tlsConnections[fd] = ssl;
                }
                return Value::integer(fd);
            });
        if (name == "tls_read")
            return biFn({"fd", "n"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a[0]);
                SSL* ssl = tlsFor(fd);
                if (!ssl) panicHere("tls_read: fd is not a TLS connection");
                int n = a.size() > 1 && a[1].k == VK::Int && a[1].i > 0 ? static_cast<int>(a[1].i) : 4096;
                std::string data(static_cast<size_t>(n), '\0');
                int got = SSL_read(ssl, data.data(), n);
                if (got < 0) panicHere(tlsError("tls read"));
                data.resize(static_cast<size_t>(got));
                Value out = Value::str(std::move(data)); out.k = VK::Bytes; return out;
            });
        if (name == "tls_write")
            return biFn({"fd", "data"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a[0]);
                SSL* ssl = tlsFor(fd);
                if (!ssl) panicHere("tls_write: fd is not a TLS connection");
                std::string data = isBuffer(a[1]) ? bytesData(a[1]) : toStr(a[1]);
                size_t sent = 0;
                while (sent < data.size()) {
                    int n = SSL_write(ssl, data.data() + sent, static_cast<int>(data.size() - sent));
                    if (n <= 0) panicHere(tlsError("tls write"));
                    sent += static_cast<size_t>(n);
                }
                return Value::integer(static_cast<int64_t>(sent));
            });
        if (name == "tls_close")
            return biFn({"fd"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a[0]);
                closeSocket(fd);
                return Value::none();
            });
        if (name == "tcp_read")
            return biFn({"fd", "n"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                size_t n = a.size() > 1 && a[1].k == VK::Int && a[1].i > 0
                               ? (size_t)a[1].i
                               : 4096;
                std::string buf(n, '\0');
                int k;
                waitSocketReady(fd, POLLIN);
                do {
                    k = ::recv(static_cast<NativeSocket>(fd), buf.data(),
                               static_cast<int>(n), 0);
                } while (k < 0 && socketInterrupted(
#ifdef _WIN32
                    WSAGetLastError()
#else
                    errno
#endif
                    ));
                if (k < 0)
                    panicHere(std::string("tcp_read: ") + socketErrorText());
                buf.resize((size_t)k);
                Value v = Value::str(std::move(buf));
                v.k = VK::Bytes;
                return v;
            });
        if (name == "tcp_write")
            return biFn({"fd", "data"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                std::string data =
                    a.size() > 1 && isBuffer(a[1])
                        ? bytesData(a[1])
                        : toStr(a.size() > 1 ? a[1] : Value());
                size_t sent = 0;
                while (sent < data.size()) {
                    waitSocketReady(fd, POLLOUT);
                    int k = ::send(static_cast<NativeSocket>(fd),
                                   data.data() + sent,
                                   static_cast<int>(data.size() - sent), 0);
                    if (k < 0) {
                        if (socketInterrupted(
#ifdef _WIN32
                            WSAGetLastError()
#else
                            errno
#endif
                            )) continue;
                        panicHere(std::string("tcp_write: ") +
                                  socketErrorText());
                    }
                    if (k == 0) break;
                    sent += (size_t)k;
                }
                return Value::integer((int64_t)sent);
            });
        if (name == "tcp_set_nodelay")
            return biFn({"fd", "enabled"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int enabled = a.size() > 1 && truthy(a[1]) ? 1 : 0;
                if (setSocketOption(fd, IPPROTO_TCP, TCP_NODELAY, &enabled,
                                    sizeof enabled) != 0)
                    panicHere(std::string("tcp_set_nodelay: ") +
                              socketErrorText());
                return Value::none();
            });
        if (name == "tcp_set_keepalive")
            return biFn({"fd", "enabled"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int enabled = a.size() > 1 && truthy(a[1]) ? 1 : 0;
                if (setSocketOption(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled,
                                    sizeof enabled) != 0)
                    panicHere(std::string("tcp_set_keepalive: ") +
                              socketErrorText());
                return Value::none();
            });
        if (name == "tcp_set_timeout")
            return biFn({"fd", "milliseconds"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int64_t requested = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                if (requested < 0 || requested > INT_MAX)
                    panicHere("tcp_set_timeout: milliseconds must be between 0 and INT_MAX");
#ifdef _WIN32
                DWORD timeout = static_cast<DWORD>(requested);
                if (setSocketOption(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                                    sizeof timeout) != 0 ||
                    setSocketOption(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                                    sizeof timeout) != 0)
#else
                timeval timeout{
                    static_cast<time_t>(requested / 1000),
                    static_cast<suseconds_t>((requested % 1000) * 1000)
                };
                if (setSocketOption(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                                    sizeof timeout) != 0 ||
                    setSocketOption(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                                    sizeof timeout) != 0)
#endif
                    panicHere(std::string("tcp_set_timeout: ") + socketErrorText());
                rememberSocketTimeout(fd, static_cast<int>(requested));
                return Value::none();
            });
        if (name == "socket_set_reuseaddr")
            return biFn({"fd", "enabled"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int enabled = a.size() > 1 && truthy(a[1]) ? 1 : 0;
                if (setSocketOption(fd, SOL_SOCKET, SO_REUSEADDR, &enabled,
                                    sizeof enabled) != 0)
                    panicHere(std::string("socket_set_reuseaddr: ") +
                              socketErrorText());
                return Value::none();
            });
        if (name == "socket_set_recv_buffer" || name == "socket_set_send_buffer")
            return biFn({"fd", "bytes"}, [name](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int bytes = a.size() > 1 && a[1].k == VK::Int ? (int)a[1].i : 0;
                if (bytes <= 0)
                    panicHere("socket buffer size must be positive");
                int option = name == "socket_set_recv_buffer" ? SO_RCVBUF : SO_SNDBUF;
                if (setSocketOption(fd, SOL_SOCKET, option, &bytes, sizeof bytes) != 0)
                    panicHere(std::string(name) + ": " + socketErrorText());
                return Value::none();
            });
        if (name == "udp_set_broadcast")
            return biFn({"fd", "enabled"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int enabled = a.size() > 1 && truthy(a[1]) ? 1 : 0;
                if (setSocketOption(fd, SOL_SOCKET, SO_BROADCAST, &enabled,
                                    sizeof enabled) != 0)
                    panicHere(std::string("udp_set_broadcast: ") +
                              socketErrorText());
                return Value::none();
            });
        if (name == "udp_set_ttl")
            return biFn({"fd", "ttl"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                int ttl = a.size() > 1 && a[1].k == VK::Int ? (int)a[1].i : 0;
                if (ttl <= 0 || ttl > 255)
                    panicHere("udp ttl must be between 1 and 255");
                if (setSocketOption(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof ttl) != 0)
                    panicHere(std::string("udp_set_ttl: ") + socketErrorText());
                return Value::none();
            });
        if (name == "close")
            return biFn({"fd"}, [](std::vector<Value>& a) -> Value {
                if (!a.empty() && a[0].k == VK::Int) closeSocket(asSocket(a[0]));
                return Value::none();
            });
        if (name == "udp_bind")
            return biFn({"addr"}, [](std::vector<Value>& a) -> Value {
                std::string bound, err;
                SocketFd fd = bindSocket(toStr(a[0]), SOCK_DGRAM, bound, err);
                if (fd == kInvalidSocket) panicHere("udp_bind: " + err);
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("fd"), Value::integer(fd));
                dictPutInPlace(d, Value::str("addr"), Value::str(bound));
                return d;
            });
        if (name == "udp_connect")
            return biFn({"fd", "addr"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                std::string addr = a.size() > 1 ? toStr(a[1]) : "";
                addrinfo* res = nullptr;
                std::string err;
                if (!resolveAddr(addr, SOCK_DGRAM, false, res, err))
                    panicHere("udp_connect: " + err);
                bool connected = false;
                for (addrinfo* ai = res; ai; ai = ai->ai_next) {
                    if (::connect(static_cast<NativeSocket>(fd), ai->ai_addr,
                                  static_cast<int>(ai->ai_addrlen)) == 0) {
                        connected = true;
                        break;
                    }
                }
                freeaddrinfo(res);
                if (!connected)
                    panicHere(std::string("udp_connect: ") + socketErrorText());
                return Value::none();
            });
        if (name == "udp_send")
            return biFn({"fd", "data"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                std::string data = a.size() > 1 && isBuffer(a[1])
                                       ? bytesData(a[1])
                                       : toStr(a.size() > 1 ? a[1] : Value());
                waitSocketReady(fd, POLLOUT);
                int k;
                do { k = ::send(static_cast<NativeSocket>(fd), data.data(),
                                static_cast<int>(data.size()), 0); }
                while (k < 0 && socketInterrupted(
#ifdef _WIN32
                    WSAGetLastError()
#else
                    errno
#endif
                    ));
                if (k < 0)
                    panicHere(std::string("udp_send: ") + socketErrorText());
                return Value::integer((int64_t)k);
            });
        if (name == "udp_recv")
            return biFn({"fd", "n"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                size_t n = a.size() > 1 && a[1].k == VK::Int && a[1].i > 0
                               ? (size_t)a[1].i : 4096;
                std::string buf(n, '\0');
                waitSocketReady(fd, POLLIN);
                int k;
                do { k = ::recv(static_cast<NativeSocket>(fd), buf.data(),
                                static_cast<int>(n), 0); }
                while (k < 0 && socketInterrupted(
#ifdef _WIN32
                    WSAGetLastError()
#else
                    errno
#endif
                    ));
                if (k < 0)
                    panicHere(std::string("udp_recv: ") + socketErrorText());
                buf.resize((size_t)k);
                Value v = Value::str(std::move(buf));
                v.k = VK::Bytes;
                return v;
            });
        if (name == "udp_send_to")
            return biFn({"fd", "data", "addr"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                std::string data =
                    a.size() > 1 && isBuffer(a[1])
                        ? bytesData(a[1])
                        : toStr(a.size() > 1 ? a[1] : Value());
                std::string addr = a.size() > 2 ? toStr(a[2]) : "";
                addrinfo* res = nullptr;
                std::string err;
                if (!resolveAddr(addr, SOCK_DGRAM, false, res, err))
                    panicHere("udp_send_to: " + err);
                int k = -1;
                for (addrinfo* ai = res; ai; ai = ai->ai_next) {
                    k = ::sendto(static_cast<NativeSocket>(fd), data.data(),
                                 static_cast<int>(data.size()), 0, ai->ai_addr,
                                 static_cast<int>(ai->ai_addrlen));
                    if (k >= 0) break;
                }
                freeaddrinfo(res);
                if (k < 0)
                    panicHere(std::string("udp_send_to: ") +
                              socketErrorText());
                return Value::integer((int64_t)k);
            });
        if (name == "udp_recv_from")
            return biFn({"fd", "n"}, [](std::vector<Value>& a) -> Value {
                SocketFd fd = asSocket(a.empty() ? Value() : a[0]);
                size_t n = a.size() > 1 && a[1].k == VK::Int && a[1].i > 0
                               ? (size_t)a[1].i
                               : 4096;
                std::string buf(n, '\0');
                sockaddr_storage ss{};
                SocketLen sl = sizeof ss;
                int k;
                waitSocketReady(fd, POLLIN);
                do {
                    k = ::recvfrom(static_cast<NativeSocket>(fd), buf.data(),
                                   static_cast<int>(n), 0, (sockaddr*)&ss, &sl);
                } while (k < 0 && socketInterrupted(
#ifdef _WIN32
                    WSAGetLastError()
#else
                    errno
#endif
                    ));
                if (k < 0)
                    panicHere(std::string("udp_recv_from: ") +
                              socketErrorText());
                buf.resize((size_t)k);
                Value v = Value::str(std::move(buf));
                v.k = VK::Bytes;
                Value d = Value::dict();
                dictPutInPlace(d, Value::str("data"), v);
                dictPutInPlace(d, Value::str("addr"),
                               Value::str(sockAddrStr((sockaddr*)&ss, sl)));
                return d;
            });
        if (name == "lookup_host")
            return biFn({"host"}, [](std::vector<Value>& a) -> Value {
                ensureWinsock();
                std::string host = a.empty() ? "" : toStr(a[0]);
                addrinfo hints{};
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_family = AF_UNSPEC;
                addrinfo* res = nullptr;
                int rc = getaddrinfo(host.c_str(), nullptr, &hints, &res);
                if (rc != 0) panicHere(std::string("lookup_host: ") +
                                       addressErrorText(rc));
                Value out = Value::list();
                for (addrinfo* ai = res; ai; ai = ai->ai_next) {
                    std::string s = sockAddrStr(ai->ai_addr, ai->ai_addrlen);
                    auto c = s.rfind(':');
                    if (c != std::string::npos) s = s.substr(0, c);
                    out.vec->push_back(Value::str(s));
                }
                freeaddrinfo(res);
                return out;
            });
        panicHere("net has no member '" + name + "'");
    }

    panicHere("unknown module '" + mod + "'");
}

// ---------------------------------------------------------------------------
// statements
// ---------------------------------------------------------------------------

static bool isResultRet(const Stmt& fn) {
    // `Result[T]` is the prelude spelling of `result[T]` (POWER_PLAN §6); both
    // must drive the raise-catch and ok-wrap paths identically.
    return fn.ret && fn.ret->kind == ast::TyKind::Name &&
           (fn.ret->name == "result" || fn.ret->name == "Result" ||
            fn.ret->name == "error.result");
}

void Interpreter::registerUsing(const Value& v) {
    std::thread::id tid = std::this_thread::get_id();
    std::lock_guard<std::mutex> lk(usingsM_);
    auto it = usings_.find(tid);
    if (it == usings_.end() || it->second.empty()) return;
    it->second.back().push_back(v);
}

void Interpreter::registerAutoDrop(const Value& v) {
    // Only values with an actual cleanup protocol participate. This keeps
    // ordinary locals cheap while making declaration-based RAII deterministic
    // and independent of the eventual garbage-collection timing.
    if (hasStructMethod(v, "drop") || hasStructMethod(v, "__del__") ||
        hasStructMethod(v, "exit") || hasStructMethod(v, "__exit__"))
        registerUsing(v);
}

void Interpreter::runUsingFrame(std::thread::id tid) {
    std::vector<Value> mine;
    {
        std::lock_guard<std::mutex> lk(usingsM_);
        auto it = usings_.find(tid);
        if (it == usings_.end() || it->second.empty()) return;
        mine = std::move(it->second.back());
        it->second.pop_back();
    }
    // LIFO: the last binding declared is the first released.
    while (!mine.empty()) {
        Value v = std::move(mine.back());
        mine.pop_back();
        releaseValue(v);
    }
}

void Interpreter::releaseValue(const Value& v) {
    try {
        if (hasStructMethod(v, "drop"))
            invokeMethod(v, "drop", {}, {}, globals_, 0, 0, nullptr);
        else if (hasStructMethod(v, "__del__"))
            invokeMethod(v, "__del__", {}, {}, globals_, 0, 0, nullptr);
        else if (hasStructMethod(v, "exit"))
            invokeMethod(v, "exit", {}, {}, globals_, 0, 0, nullptr);
        else if (hasStructMethod(v, "__exit__"))
            invokeMethod(v, "__exit__", {}, {}, globals_, 0, 0, nullptr);
    } catch (...) {
    }
}

void Interpreter::execBlock(const std::vector<ast::StmtP>& body, Env env) {
    // Every lexical block owns a cleanup frame. It is intentionally created
    // even when the block has no visible `using`: a plain local declaration can
    // construct a Drop-capable value, and cleanup must also run on return,
    // raise, break, and continue while the frame is being unwound.
    const std::thread::id tid = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lk(usingsM_);
        usings_[tid].emplace_back();
    }
    struct UsingGuard {
        Interpreter* self;
        std::thread::id tid;
        bool active;
        ~UsingGuard() { if (active) self->runUsingFrame(tid); }
    } usingGuard{this, tid, true};

    // Fast path: no Label statements in this block, execute straight through.
    bool hasLabel = false;
    for (const auto& st : body)
        if (st->kind == ast::StKind::Label) { hasLabel = true; break; }
    if (!hasLabel) {
        for (const auto& st : body) exec(*st, env);
        return;
    }
    // Label-aware path: build label -> statement index, then run with jumps.
    std::map<std::string, size_t> labels;
    for (size_t i = 0; i < body.size(); ++i)
        if (body[i]->kind == ast::StKind::Label) {
            const std::string& name = body[i]->label;
            if (labels.count(name)) {
                panicHere("label '" + name + "' defined more than once");
            }
            labels[name] = i;
        }
    size_t i = 0;
    while (i < body.size()) {
        try {
            exec(*body[i], env);
            ++i;
        } catch (SignalGoto& g) {
            auto it = labels.find(g.label);
            if (it == labels.end()) throw;        // not ours → unwind outward
            i = it->second;                       // land on the labeled statement
        }
    }
}

void Interpreter::exec(const Stmt& s, Env env) {
    if (g_currentTask && g_currentTask->aborted.load())
        throw SignalCancel{};
    // A statement is the interpreter's mutation boundary.  Waking select
    // waiters here lets guards over mutable containers use the same generation
    // based condition variable as channels/tasks instead of a periodic poll.
    struct SelectMutationPulse {
        ~SelectMutationPulse() { notifySelectWaiters(); }
    } selectMutationPulse;
    switch (s.kind) {
        case ast::StKind::Pass:
        case ast::StKind::Export:
            return;

        case ast::StKind::FuncDef: {
            Value f;
            f.k = VK::Fn;
            f.fn = &s;
            f.env = env;
            env->vars[s.name] = std::move(f);
            return;
        }

        case ast::StKind::ConstDecl:
        case ast::StKind::VarDecl: {
            Value v = s.value ? eval(*s.value, env) : Value::none();
            if (s.declType && s.declType->kind == ast::TyKind::Name)
                v.declTyName = s.declType->name;
            // a declaration ALWAYS creates a new binding in the current frame
            // (shadowing) instead of assigning into an outer binding of the
            // same name — lexical scope semantics, mirrors the checker.
            registerAutoDrop(v);
            bindDecl(*s.target, std::move(v), env);
            return;
        }

        case ast::StKind::LocalDecl: {
            // force a NEW binding in the current frame (shadow allowed despite
            // `local` being strict about same-scope re-decl at check time).
            Value v = s.value ? eval(*s.value, env) : Value::none();
            if (s.declType && s.declType->kind == ast::TyKind::Name)
                v.declTyName = s.declType->name;
            if (!s.target || s.target->kind != ast::ExKind::Ident) return;
            registerAutoDrop(v);
            env->vars[s.target->text] = std::move(v);
            return;
        }

        case ast::StKind::GlobalDecl: {
            // write/read the module top-level binding.
            Value v = s.value ? eval(*s.value, env) : Value::none();
            if (s.declType && s.declType->kind == ast::TyKind::Name)
                v.declTyName = s.declType->name;
            if (!s.target || s.target->kind != ast::ExKind::Ident) return;
            EnvS* root = env->root();
            if (s.value) root->vars[s.target->text] = std::move(v);
            return;
        }

        case ast::StKind::TempDecl: {
            // like a normal var decl, but carries a compile-time use budget
            // (enforced in the checker); runtime treats it as an ordinary binding.
            Value v = s.value ? eval(*s.value, env) : Value::none();
            if (s.declType && s.declType->kind == ast::TyKind::Name)
                v.declTyName = s.declType->name;
            if (!s.tempVarName.empty()) {
                registerAutoDrop(v);
                env->vars[s.tempVarName] = std::move(v);
            }
            return;
        }

        case ast::StKind::BucketDecl: {
            const std::string& n = s.tempVarName;
            if (s.bucketRelease) {
                // move a parked value back to a normal variable.
                auto it = bucket_.find(n);
                if (it == bucket_.end()) panicHere("bucket: '" + n + "' is not parked");
                env->vars[n] = std::move(it->second);
                bucket_.erase(it);
            } else {
                // park: store in the bucket store, remove from normal scope.
                Value v = s.value ? eval(*s.value, env) : Value::none();
                env->unbind(n);
                bucket_[n] = std::move(v);
            }
            return;
        }

        case ast::StKind::Del: {
            if (s.exprs.empty()) return;
            const Expr& tgt = *s.exprs[0];
            switch (tgt.kind) {
                case ast::ExKind::Ident:
                    if (!env->unbind(tgt.text))
                        panicHere("del: undefined variable '" + tgt.text + "'");
                    return;
                case ast::ExKind::Index: {
                    Value cont = eval(*tgt.lhs, env);
                    if (cont.k == VK::Weak) cont = lockHeap(cont);
                    Value idx = eval(*tgt.rhs, env);
                    if (cont.k == VK::Dict) {
                        for (size_t i = 0; i < cont.map->size(); ++i)
                            if (valEq((*cont.map)[i].first, idx)) {
                                cont.map->erase(cont.map->begin() + (long)i);
                                return;
                            }
                        panicHere("del: dict has no key");
                    }
                    if (cont.k == VK::List || cont.k == VK::Tuple) {
                        size_t k = normIndex((int64_t)cont.vec->size(), idx.i);
                        cont.vec->erase(cont.vec->begin() + (long)k);
                        return;
                    }
                    panicHere("del: unsupported index target");
                }
                case ast::ExKind::Member: {
                    Value base = eval(*tgt.lhs, env);
                    if (base.k == VK::Weak) base = lockHeap(base);
                    const std::string& fn = tgt.text;
                    if (base.k == VK::Struct) {
                        for (auto it = base.fields.begin(); it != base.fields.end(); ++it)
                            if (it->first == fn) { base.fields.erase(it); return; }
                    } else if (base.k == VK::Heap) {
                        for (auto it = base.heap->fields.begin(); it != base.heap->fields.end(); ++it)
                            if (it->first == fn) { base.heap->fields.erase(it); return; }
                    }
                    panicHere("del: struct has no field '" + fn + "'");
                }
                default:
                    panicHere("del: unsupported target");
            }
        }

        case ast::StKind::Yield:
            if (g_generatorProducer) {
                g_generatorProducer->yield(
                    !s.exprs.empty() ? eval(*s.exprs[0], env) : Value::none());
                return;
            }
            if (yieldSinks_.empty())
                panicHere("'yield' outside of a generator function");
            yieldSinks_.back()->push_back(
                !s.exprs.empty() ? eval(*s.exprs[0], env) : Value::none());
            return;

        case ast::StKind::StructDef: {
            structs_[s.name] = &s;
            structEnv_[s.name] = env;
            registerDerivedSerdeTraits(s, env);
            env->vars[s.name] = Value::module("__struct__:" + s.name);
            return;
        }

        case ast::StKind::EnumDef: {
            enums_[s.name] = &s;
            registerEnumDerive(s);
            registerDerivedSerdeTraits(s, env);
            env->vars[s.name] = Value::module("__enum__:" + s.name);
            return;
        }

        case ast::StKind::TraitDef:
            traits_[s.name] = &s;
            return;

        case ast::StKind::ExprStmt:
            for (const auto& e : s.exprs) {
                bool parallel = false;
                for (const auto& d : s.decorators)
                    if (d.bracket && d.name == "par") { parallel = true; break; }
                if (parallel) evalParallelDecoratorExpr(*e, env);
                else eval(*e, env);
            }
            return;

        case ast::StKind::Assign: {
            size_t n = s.exprs.size();
            size_t nt = (n % 2 == 0) ? n / 2 : n - 1;
            std::vector<Value> vals;
            bool parallel = false;
            for (const auto& d : s.decorators)
                if (d.bracket && d.name == "par") { parallel = true; break; }
            for (size_t i = nt; i < n; ++i)
                vals.push_back(parallel
                                   ? evalParallelDecoratorExpr(*s.exprs[i], env)
                                   : eval(*s.exprs[i], env));
            if (n % 2 != 0 && nt > 1) {
                const Value& src = vals[0];
                if ((src.k == VK::Tuple || src.k == VK::List) &&
                    src.vec->size() == nt) {
                    for (size_t i = 0; i < nt; ++i) {
                        if (s.exprs[i]->kind == ast::ExKind::Ident &&
                            !env->findRef(s.exprs[i]->text))
                            registerAutoDrop((*src.vec)[i]);
                        assignTo(*s.exprs[i], (*src.vec)[i], env);
                    }
                    return;
                }
                panicHere("cannot destructure assignment value");
            }
            if (vals.size() != nt) panicHere("assignment target/value mismatch");
            for (size_t i = 0; i < nt; ++i) {
                if (s.exprs[i]->kind == ast::ExKind::Ident &&
                    !env->findRef(s.exprs[i]->text))
                    registerAutoDrop(vals[i]);
                assignTo(*s.exprs[i], vals[i], env);
            }
            return;
        }

        case ast::StKind::AugAssign: {
            if (s.augOp == "?" "?=") {
                // `a ?? = b`: assign only when `a` is none (short-circuit).
                Value cur = eval(*s.exprs[0], env);
                if (cur.isNone())
                    assignTo(*s.exprs[0], eval(*s.exprs[1], env), env);
                return;
            }
            if (s.augOp == "@=") {
                // PEP 465: `a @= b` calls `a.__imatmul__(b)` when defined, and
                // otherwise falls back to `a = a @ b` (matmul/`__matmul__`).
                Value cur = eval(*s.exprs[0], env);
                Value rhs = eval(*s.exprs[1], env);
                Value res = hasStructMethod(cur, "__imatmul__")
                                ? invokeMethod(cur, "__imatmul__", {rhs}, {},
                                               globals_, s.span.line,
                                               s.span.col, nullptr)
                                : binop("@", cur, rhs, s.span.line, s.span.col);
                assignTo(*s.exprs[0], res, env);
                return;
            }
            Value cur = eval(*s.exprs[0], env);
            Value rhs = eval(*s.exprs[1], env);
            auto opName = [](const std::string& op) -> std::string {
                static const std::unordered_map<std::string, std::string> names = {
                    {"+", "add"}, {"-", "sub"}, {"*", "mul"},
                    {"/", "div"}, {"%", "mod"}, {"**", "pow"},
                    {"//", "floor_div"}, {"<<", "shl"}, {">>", "shr"},
                    {"&", "bit_and"}, {"|", "bit_or"}, {"^", "bit_xor"},
                    {"@", "matmul"}};
                auto it = names.find(op);
                return it == names.end() ? std::string() : it->second;
            };
            std::string op =
                s.augOp.empty() ? "+" : s.augOp.substr(0, s.augOp.size() - 1);
            std::string name = opName(op);
            if (!name.empty() && (cur.k == VK::Struct || cur.k == VK::Heap)) {
                std::string assignName = name + "_assign";
                if (hasStructMethod(cur, assignName)) {
                    Value res = invokeMethod(cur, assignName, {rhs}, {}, env,
                                             s.span.line, s.span.col, nullptr);
                    assignTo(*s.exprs[0], res, env);
                    return;
                }
            }
            assignTo(*s.exprs[0], binop(op, cur, rhs, s.span.line, s.span.col), env);
            return;
        }

        case ast::StKind::Return:
            throw SignalReturn{s.exprs.empty() ? Value::none()
                                               : eval(*s.exprs[0], env)};

        case ast::StKind::Raise: {
            Value err = eval(*s.exprs[0], env);
            throw SignalRaise{Value::resultErr(std::move(err))};
        }

        case ast::StKind::Break:    throw SignalBreak{s.label};
        case ast::StKind::Continue: throw SignalContinue{s.label};

        case ast::StKind::Defer: {
            Deferred d = prepareDeferred(*s.exprs[0], env);
            std::thread::id tid = std::this_thread::get_id();
            bool immediate = false;
            {
                std::lock_guard<std::mutex> lk(defersM_);
                auto& stack = defers_[tid];
                if (stack.empty())
                    immediate = true;
                else
                    stack.back().push_back(std::move(d));
            }
            if (immediate) {
                try {
                    callValue(d.callee, d.args, 0, 0);
                } catch (...) {
                }
            }
            return;
        }

        // `with e1 as n1, e2 as n2 { body }`: enter each manager left-to-right
        // (binding its name to the enter result), run the body, then exit each in
        // reverse order -- on normal completion and on a raised error. An exit
        // that returns truthy suppresses the error (PEP 343).
        case ast::StKind::With: {
            Env child = makeChild(env);
            std::vector<std::pair<Value, std::string>> entered;
            auto enterOne = [&](Value cm, const std::string& name) {
                Value enteredVal = cm;
                if (hasStructMethod(cm, "enter"))
                    enteredVal = invokeMethod(cm, "enter", {}, {}, env, 0, 0, nullptr);
                else if (hasStructMethod(cm, "__enter__"))
                    enteredVal =
                        invokeMethod(cm, "__enter__", {}, {}, env, 0, 0, nullptr);
                if (!name.empty()) child->vars[name] = enteredVal;
                std::string exitName;
                if (hasStructMethod(cm, "exit")) exitName = "exit";
                else if (hasStructMethod(cm, "__exit__")) exitName = "__exit__";
                entered.emplace_back(cm, exitName);
            };
            auto exitArgs = [&](const Value& cm, const std::string& exitName,
                                const Value* exc) -> std::vector<Value> {
                int arity = structMethodArity(cm, exitName);
                if (arity < 0) arity = 0;
                std::vector<Value> args;
                if (exc) {
                    // PEP 343: Exit(exc_type, exc_value, traceback). A shorter
                    // declared signature receives the leading arguments, so the
                    // existing `fn exit(self) -> Bool` form keeps working.
                    if (arity >= 1) {
                        if (arity == 1) args.push_back(*exc);
                        else {
                            args.push_back(Value::str(typeName(*exc)));
                            args.push_back(*exc);
                            if (arity >= 3) args.push_back(Value::none());
                        }
                    }
                } else if (arity > 0) {
                    // Normal completion: (None, None, None) as in PEP 343.
                    args.assign((size_t)arity, Value::none());
                }
                while ((int)args.size() < arity) args.push_back(Value::none());
                return args;
            };
            auto runExits = [&](bool* suppress, const Value* exc) {
                for (auto it = entered.rbegin(); it != entered.rend(); ++it) {
                    if (it->second.empty()) continue;
                    try {
                        Value r = invokeMethod(it->first, it->second,
                                               exitArgs(it->first, it->second, exc),
                                               {}, env, 0, 0, nullptr);
                        if (suppress && truthy(r)) *suppress = true;
                    } catch (...) {
                    }
                }
            };
            try {
                for (size_t i = 0; i < s.exprs.size(); ++i) {
                    Value cm = eval(*s.exprs[i], env);
                    enterOne(cm, i < s.withNames.size() ? s.withNames[i]
                                                        : std::string());
                }
            } catch (...) {
                runExits(nullptr, nullptr);
                throw;
            }
            try {
                execBlock(s.body, child);
            } catch (const SignalRaise& sr) {
                bool sup = false;
                Value err = sr.errResult.payload.empty()
                                ? Value::none()
                                : sr.errResult.payload[0];
                runExits(&sup, &err);
                if (!sup) throw;
                return;
            } catch (...) {
                runExits(nullptr, nullptr);
                throw;
            }
            runExits(nullptr, nullptr);
            return;
        }

        // `using name = expr;`: bind now, release via drop() when the enclosing
        // block exits (see execBlock's using frame).
        case ast::StKind::Using: {
            if (s.value) {
                Value v = eval(*s.value, env);
                if (s.target && s.target->kind == ast::ExKind::Ident)
                    env->vars[s.target->text] = v;
                registerUsing(v);
            }
            return;
        }

        case ast::StKind::ComptimeBlock:
            // The checker already evaluated the block; at runtime it is an
            // ordinary scoped block (any `const` bindings inside stay local).
            execBlock(s.body, makeChild(env));
            return;

            case ast::StKind::If:
                // block bodies get a fresh child frame so `var` shadowing matches
                // the checker's lexical scopes (previously the same env was used).
                //
                // The else branch used to iterate its statements and give each
                // one its own makeChild(env), which is not the same thing: a
                // declaration in one statement became invisible to the next, so
                //
                //     if false { print(0) } else { var y = 2; print(y) }
                //
                // panicked with "undefined variable 'y'". When the outer scope
                // happened to have a binding of the same name it was worse --
                // silently reading the wrong one. One child env for the whole
                // block, matching the then branch and the elif branch below, is
                // what the language means. (The bytecode fast path was correct
                // here by accident, which is why gate 4's tree-vs-VM comparison
                // is the thing that found it.)
                if (truthyValue(eval(*s.exprs[0], env)))
                    execBlock(s.body, makeChild(env));
                else if (!s.elseBody.empty())
                    execBlock(s.elseBody, makeChild(env));
                return;

        case ast::StKind::Try: {
            try {
                execBlock(s.body, makeChild(env));
            } catch (const SignalRaise& sr) {
                if (s.catchParam.empty()) {
                    if (!s.elseBody.empty()) execBlock(s.elseBody, makeChild(env));
                } else {
                    Env child = makeChild(env);
                    child->vars[s.catchParam] =
                        (sr.errResult.payload.empty())
                            ? Value::none()
                            : sr.errResult.payload[0];
                    execBlock(s.elseBody, child);
                }
            }
            return;
        }

        case ast::StKind::While:
            {
            bool broke = false;
            while (truthyValue(eval(*s.exprs[0], env))) {
                try {
                    execBlock(s.body, makeChild(env));
                } catch (const SignalBreak& b) {
                    if (!b.label.empty() && b.label != s.label) throw;
                    broke = true;
                    break;
                } catch (const SignalContinue& c) {
                    if (!c.label.empty() && c.label != s.label) throw;
                    continue;
                }
            }
            if (!broke && !s.elseBody.empty())
                execBlock(s.elseBody, makeChild(env));
            return;
            }

        case ast::StKind::DoWhile:
            // `do { body } while cond ;` — body runs once, then cond decides.
            // Search form `do { ... } while (pat = expr) ;` binds the pattern
            // from cond's value in a fresh scope each round.
            {
                bool first = true;
                for (;;) {
                    Env child = makeChild(env);
                    if (!first) {
                        Value v = eval(*s.cond, env);
                        if (s.pat) matchPat(*s.pat, v, child);
                        if (!truthyValue(v)) break;
                    }
                    first = false;
                    try {
                        execBlock(s.body, child);
                    } catch (const SignalBreak& b) {
                        if (!b.label.empty() && b.label != s.label) throw;
                        break;
                    } catch (const SignalContinue& c) {
                        if (!c.label.empty() && c.label != s.label) throw;
                    }
                }
            }
            return;

        case ast::StKind::Gather:
            // Worklist loop: `gather { seeds } { body }`. Seeds are evaluated
            // first and appended to an empty worklist; each `gather <expr>,`
            // in the body appends an item. The loop runs until the worklist
            // empties. A signal result stops collection (success or not).
            {
                std::vector<Value> work;
                for (const auto& se : s.seedExprs)
                    work.push_back(eval(*se, env));
                bool overflow = false;
                for (size_t idx = 0; !overflow; ++idx) {
                    if (idx >= work.size()) break;
                    Env child = makeChild(env);
                    Value item = work[idx];
                    child->vars["item"] = item;          // each iteration binds `item`
                    try {
                        execBlock(s.body, child);
                    } catch (const SignalGather& g) {
                        if (g.stop) break;
                        work.push_back(g.value);          // schedule another trip
                    } catch (const SignalBreak& b) {
                        if (!b.label.empty() && b.label != s.label) throw;
                        break;
                    } catch (const SignalContinue& c) {
                        if (!c.label.empty() && c.label != s.label) throw;
                        continue;
                    }
                    if (work.size() > static_cast<size_t>(gatherBudget_))
                        overflow = true;
                }
                if (overflow)
                    panicHere("gather: worklist exceeded the iteration budget");
            }
            return;

        case ast::StKind::GatherStmt:
            // `gather <expr>,` — append an item to the enclosing worklist.
            throw SignalGather{false, eval(*s.exprs[0], env)};

        case ast::StKind::Goto:
            // `goto label;` — unwinds to the block that owns `label:` and jumps
            // to it (the labeled statement runs, then execution continues). A
            // Label has no side effect of its own, so jumping to `label_index`
            // is equivalent to C's "land on the labeled statement".
            throw SignalGoto{s.label};

        case ast::StKind::Label:
            if (!s.body.empty()) exec(*s.body[0], env);   // run labeled statement
            return;

        case ast::StKind::For: {
            // Check for @[par] decorator on the for statement (POWER_PLAN §4.4)
            bool isParallel = false;
            for (const auto& d : s.decorators) {
                if (d.name == "par") { isParallel = true; break; }
            }
            if (isParallel) {
                // POWER_PLAN §4.4: `@[par] for x in xs { … }` runs the body
                // concurrently across the worker pool. Lower to
                // `pat.parallel.par_iter(xs).for_each(fn (it) { … })`; the
                // synthetic native closure re-binds the original loop pattern
                // against each element, exactly like a serial `for`.
                Value seq = eval(*s.exprs[0], env);
                const ast::Stmt* loop = &s;
                Env base = env;
                Value bodyFn = biFn({"it"}, [this, loop, base](std::vector<Value>& a) -> Value {
                    Value item = a.empty() ? Value::none() : a[0];
                    Env child = makeChild(base);
                    matchPat(*loop->pat, item, child);
                    execBlock(loop->body, child);
                    // A simple binding is returned so @[par] over a list can
                    // write an updated loop value back into its original
                    // index. Destructured patterns retain the serial
                    // side-effect-only behavior.
                    if (loop->pat && loop->pat->kind == ast::PatKind::Bind) {
                        if (const Value* updated = child->find(loop->pat->bindName))
                            return *updated;
                    }
                    return item;
                });
                Value mod = loadModuleFile("pat.parallel");
                if (mod.k != VK::Module)
                    panicHere("`@[par]` requires the pat.parallel module");
                const char* constructor = seq.k == VK::List
                                              ? "par_iter_mut"
                                              : "par_iter";
                Value parIterFn = moduleMember(mod.typeName, constructor);
                Value parIterRes =
                    callValue(parIterFn, {seq}, s.span.line, s.span.col);
                // A struct method resolves through invokeMethod (memberRead on
                // a struct only sees fields), so dispatch `for_each` with the
                // synthetic body closure as its argument.
                const char* method = seq.k == VK::List ? "for_each_mut" : "for_each";
                invokeMethod(parIterRes, method, {bodyFn}, {}, env,
                             s.span.line, s.span.col, nullptr);
                if (!s.elseBody.empty()) execBlock(s.elseBody, makeChild(env));
                return;
            }
            Value seq = eval(*s.exprs[0], env);
            bool broke = false;
            iterateSeq(seq,
                       [&](Value& item, Env&) {
                           Env child = makeChild(env);
                           matchPat(*s.pat, item, child);
                           try {
                               execBlock(s.body, child);
                               return true;
                           } catch (const SignalBreak& b) {
                               if (!b.label.empty() && b.label != s.label)
                                   throw;
                               broke = true;
                               return false;
                           } catch (const SignalContinue& c) {
                               if (!c.label.empty() && c.label != s.label)
                                   throw;
                               return true;
                           }
                       },
                       env, s.pat && s.pat->kind == ast::PatKind::Tuple);
            if (!broke && !s.elseBody.empty())
                execBlock(s.elseBody, makeChild(env));
            return;
        }

        case ast::StKind::Match: {
            Value subj = eval(*s.exprs[0], env);
            for (const auto& arm : s.arms) {
                Env armEnv = makeChild(env);
                if (!matchPat(*arm.pat, subj, armEnv)) continue;
                if (arm.guard && !truthyValue(eval(*arm.guard, armEnv))) continue;
                execBlock(arm.body, armEnv);
                return;
            }
            // no arm matched: fall through silently
            return;
        }

        case ast::StKind::Select:
            selectExec(s, env);
            return;

        case ast::StKind::Unsafe:
            execBlock(s.body, makeChild(env));
            return;

        case ast::StKind::Spawn:
            spawnCall(*s.exprs[0], env);
            return;

        default:
            panicHere("internal: unexpected statement at runtime");
    }
}

// ---------------------------------------------------------------------------
// expressions
// ---------------------------------------------------------------------------

bool Interpreter::isCmpOp(const std::string& op) {
    return op == "<" || op == "<=" || op == ">" || op == ">=";
}

// Type-name classification for `is`/`as`/casts and integral method width.
// Accepts the full spelling surface: classic lowercase micros (i4..i256,
// u4..u256, f4..f256, uf4..uf256, isize/usize, b8.., char8..) plus the
// capitalized primitives and caps width families (Int/UInt/Float/UFloat,
// Int4..UInt256, Float4..UFloat256, ISize/USize, Bool8.., Char8..).
static bool allDigits(const std::string& s, size_t from) {
    return s.size() > from &&
           s.find_first_not_of("0123456789", from) == std::string::npos;
}

// Width/signedness for an integer type NAME; returns false for unknown.
static bool intNameBits(const std::string& n, int& bits, bool& isUnsigned) {
    if (n.empty() || n == "Int" || n == "int" || n == "ISize" ||
        n == "isize") { bits = 64; isUnsigned = false; return true; }
    if (n == "UInt" || n == "uint" || n == "USize" || n == "usize") {
        bits = 64; isUnsigned = true; return true; }
    if (n.rfind("UInt", 0) == 0 && allDigits(n, 4)) {
        bits = atoi(n.c_str() + 4); isUnsigned = true; return true; }
    if (n.rfind("Int", 0) == 0 && allDigits(n, 3)) {
        bits = atoi(n.c_str() + 3); isUnsigned = false; return true; }
    if (n.size() >= 2 && n[0] == 'u' && isdigit((unsigned char)n[1]) &&
        allDigits(n, 1)) { bits = atoi(n.c_str() + 1); isUnsigned = true; return true; }
    if (n.size() >= 2 && n[0] == 'i' && isdigit((unsigned char)n[1]) &&
        allDigits(n, 1)) { bits = atoi(n.c_str() + 1); isUnsigned = false; return true; }
    return false;
}

static bool isFloatTypeName(const std::string& t) {
    if (t == "Float" || t == "float" || t == "UFloat") return true;
    if (t.rfind("UFloat", 0) == 0 && allDigits(t, 6)) return true;
    if (t.rfind("Float", 0) == 0 && allDigits(t, 5)) return true;
    if (t.rfind("uf", 0) == 0 && t.size() >= 3 &&
        isdigit((unsigned char)t[2]) && allDigits(t, 2)) return true;
    if (t.size() >= 2 && t[0] == 'f' && isdigit((unsigned char)t[1]) &&
        allDigits(t, 1)) return true;
    return false;
}

static bool isBoolTypeName(const std::string& t) {
    if (t == "Bool" || t == "bool") return true;
    if (t.rfind("Bool", 0) == 0 && allDigits(t, 4)) return true;
    if (t.size() >= 2 && t[0] == 'b' && isdigit((unsigned char)t[1]) &&
        allDigits(t, 1)) return true;
    return false;
}

static bool isCharTypeName(const std::string& t) {
    if (t == "Char" || t == "char") return true;
    if (t.rfind("Char", 0) == 0 && allDigits(t, 4)) return true;
    if (t.rfind("char", 0) == 0 && t.size() > 4 &&
        t.find_first_not_of("0123456789", 4) == std::string::npos) return true;
    return false;
}

static bool typeTestMatches(const Value& v, const std::string& t) {
    if (t == "none") return v.k == VK::None;
    if (t == "Str" || t == "str" || t == "String" || t == "string" ||
        t == "strings")
        return v.k == VK::Str;
    if (t == "bytes") return v.k == VK::Bytes;
    if (t == "bytearray") return v.k == VK::ByteArray;
    if (t == "memoryview") return v.k == VK::View;
    if (t == "Complex") return v.k == VK::Complex;
    if (t == "Decimal") return v.k == VK::Decimal;
    if (t == "BigInt" || t == "bigint" || t == "big_int")
        return v.k == VK::BigInt;
    if (t == "Rational") return v.k == VK::Rational;
    if (isCharTypeName(t)) return v.k == VK::Char;
    if (isBoolTypeName(t)) return v.k == VK::Bool;
    int bits; bool isUnsigned;
    if (intNameBits(t, bits, isUnsigned)) return v.k == VK::Int;
    if (isFloatTypeName(t)) return v.k == VK::Float;
    if (t == "list") return v.k == VK::List;
    if (t == "dict") return v.k == VK::Dict;
    if (t == "set")  return v.k == VK::Set;
    if (t == "tuple") return v.k == VK::Tuple;
    if (t == "result" || t == "Result") return v.k == VK::Result;
    if (v.k == VK::Struct && v.typeName == t) return true;
    if (v.k == VK::Heap && v.heap->typeName == t) return true;
    if (v.k == VK::EnumV && v.typeName == t) return true;
    return false;
}

Value Interpreter::eval(const Expr& e, Env env) {
    switch (e.kind) {
        case ast::ExKind::Int:
            return Value::integer(parseIntText(e.text));
        case ast::ExKind::Float:
            return Value::floating(strtod(stripUnderscores(e.text).c_str(), nullptr));
        case ast::ExKind::CharLit:
            return Value::chr(decodeCharText(e.text));

        case ast::ExKind::Str: {
            switch (e.flavor) {
                case ast::StrFlavor::Raw:   return Value::str(e.text);
                case ast::StrFlavor::Normal:return Value::str(decodeEscapes(e.text));
                case ast::StrFlavor::Byte: {
                    Value b = Value::str(decodeEscapes(e.text));
                    b.k = VK::Bytes;
                    return b;
                }
                case ast::StrFlavor::C: {
                    Value p = Value::str(decodeEscapes(e.text));
                    p.k = VK::Ptr;
                    return p;
                }
            }
            break;
        }

        case ast::ExKind::FString:
            return formatFString(e, env);

        case ast::ExKind::Ident: {
            if (e.text == "true") return Value::boolean(true);
            if (e.text == "false") return Value::boolean(false);
            if (e.text == "none") return Value::none();
            if (const Value* v = env->find(e.text)) return *v;
            auto fi = funcs_.find(e.text);
            if (fi != funcs_.end()) {
                Value f;
                f.k = VK::Fn;
                f.fn = fi->second;
                f.env = globals_;
                return f;
            }
            if (structs_.count(e.text)) {
                Value m;
                m.k = VK::Module;
                m.typeName = "__struct__:" + e.text;
                return m;
            }
            if (enums_.count(e.text)) {
                Value m;
                m.k = VK::Module;
                m.typeName = "__enum__:" + e.text;
                return m;
            }
            panicHere("undefined variable '" + e.text + "'");
        }

        case ast::ExKind::Unary: {
            if (e.op == "spawn") return spawnCall(*e.rhs, env);
            if (e.op == "await") {
                // POWER_PLAN §2: awaiting a Task (ThreadH) joins it and yields
                // its return value; awaiting a Timer sleeps until its deadline;
                // awaiting any other value is the identity (a completed future).
                Value fut = eval(*e.rhs, env);
                if (fut.k == VK::ThreadH) {
                    Value r = awaitTask(fut);
                    if (r.k == VK::None) return Value::none();
                    return r;
                }
                if (fut.k == VK::Timer) {
                    while (fut.deadlineMs > nowMs())
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    // A timer wait is a cooperative cancellation point. An
                    // aborted task may wake naturally when its deadline
                    // arrives, but it must unwind before executing the next
                    // user statement.
                    if (g_currentTask && g_currentTask->aborted.load())
                        throw SignalCancel{};
                    return Value::none();
                }
                return fut;
            }
            if (e.op == "try") {
                Value t = eval(*e.rhs, env);
                if (t.k == VK::Result) {
                    if (t.variant == "err") throw SignalRaise{t};
                    return t.payload[0];
                }
                return t;
            }
            if (e.op == "&" || e.op == "&mut" || e.op == "*")
                return eval(*e.rhs, env);
            Value v = eval(*e.rhs, env);
            if (v.k == VK::Struct || v.k == VK::Heap) {
                const std::string method = e.op == "-" ? "neg" :
                                           e.op == "+" ? "pos" :
                                           e.op == "~" ? "invert" : "";
                if (!method.empty() && hasStructMethod(v, method))
                    return invokeMethod(v, method, {}, {}, env, e.span.line,
                                        e.span.col, nullptr);
            }
            if (e.op == "-") {
                if (v.k == VK::Int) { v.i = checkedInt(-i128(v.i)); return v; }
                if (v.k == VK::Float) { v.d = -v.d; return v; }
                if (v.k == VK::BigFloat) return bfBinary(Value::bigFloatNum("0", v.bfPrec), v, '-');
                panicHere("unary '-' expects a number");
            }
            if (e.op == "+") {
                if (v.k == VK::Int || v.k == VK::Float || v.k == VK::BigFloat) return v;
                panicHere("unary '+' expects a number");
            }
            if (e.op == "~") {
                if (v.k == VK::Int) { v.i = ~v.i; return v; }
                panicHere("unary '~' expects an integer");
            }
            if (e.op == "not") return Value::boolean(!truthyValue(v));
            panicHere("unknown unary operator '" + e.op + "'");
        }

        case ast::ExKind::Binary: {
            const std::string& op = e.op;

            if (op == "and") {
                if (!truthyValue(eval(*e.lhs, env))) return Value::boolean(false);
                return Value::boolean(truthyValue(eval(*e.rhs, env)));
            }
            if (op == "or") {
                if (truthyValue(eval(*e.lhs, env))) return Value::boolean(true);
                return Value::boolean(truthyValue(eval(*e.rhs, env)));
            }
            if ((op == ".." || op == "..=") && !e.rhs) {
                int64_t lo = eval(*e.lhs, env).i;
                Value r;
                r.k = VK::Range;
                r.lo = lo;
                r.hi = -1;                      // open-ended sentinel
                return r;
            }

            if (isCmpOp(op)) {
                if (e.lhs->kind == ast::ExKind::Binary &&
                    isCmpOp(e.lhs->op))
                    return Value::boolean(evalCmpChain(e, env));
                return compareOne(op, eval(*e.lhs, env), eval(*e.rhs, env));
            }

            Value l = eval(*e.lhs, env);

            if (op == "is") {
                if (e.rhs->kind != ast::ExKind::Ident)
                    panicHere("'is' expects a type or none");
                const std::string& tn = e.rhs->text;
                if (tn == "none") return Value::boolean(l.k == VK::None);
                return Value::boolean(typeTestMatches(l, tn));
            }

            Value r = eval(*e.rhs, env);

            if (op == "in") {
                if ((r.k == VK::Struct || r.k == VK::Heap) &&
                    hasStructMethod(r, "contains"))
                    return Value::boolean(truthy(invokeMethod(r, "contains", {l}, {}, env,
                                                               e.span.line, e.span.col, nullptr)));
                switch (r.k) {
                    case VK::List:
                    case VK::Set:
                    case VK::Tuple:
                    case VK::Deque:
                        for (const auto& el : *r.vec)
                            if (valuesEqual(l, el)) return Value::boolean(true);
                        return Value::boolean(false);
                    case VK::Dict:
                        for (const auto& kv : *r.map)
                            if (valuesEqual(l, kv.first)) return Value::boolean(true);
                        return Value::boolean(false);
                    case VK::Counter:
                        for (const auto& kv : *r.map)
                            if (kv.second.i != 0 && valuesEqual(l, kv.first))
                                return Value::boolean(true);
                        return Value::boolean(false);
                    case VK::Str:
                        if (l.k != VK::Str)
                            panicHere("'in' on strings needs a string needle");
                        return Value::boolean(r.s.find(l.s) != std::string::npos);
                    case VK::Bytes:
                    case VK::ByteArray:
                    case VK::View: {
                        std::string hay = bytesData(r);
                        if (isBuffer(l))
                            return Value::boolean(hay.find(bytesData(l)) !=
                                                  std::string::npos);
                        if (l.k == VK::Int)
                            return Value::boolean(
                                hay.find((char)(l.i & 0xff)) !=
                                std::string::npos);
                        panicHere("'in' on bytes needs an int or bytes needle");
                    }
                    case VK::Range:
                        return Value::boolean(
                            r.step > 0 && l.i >= r.lo &&
                            (r.inclusive ? l.i <= r.hi : l.i < r.hi) &&
                            ((l.i - r.lo) % r.step == 0));
                    default:
                        panicHere("'in' unsupported operand");
                }
            }

            if (op == ".." || op == "..=") {
                Value out = Value::rangeV(l.i, r.i, op == "..=");
                if (e.rangeStep) out.step = eval(*e.rangeStep, env).i;
                if (out.step <= 0) panicHere("range step must be positive");
                return out;
            }

            return binop(op, l, r, e.span.line, e.span.col);
        }

        case ast::ExKind::Call: {
            // chan[elem](cap: n)
            if (e.lhs->kind == ast::ExKind::Index && e.lhs->lhs &&
                e.lhs->lhs->kind == ast::ExKind::Ident &&
                e.lhs->lhs->text == "chan") {
                Value c;
                c.k = VK::Chan;
                c.chan = std::make_shared<ChanImpl>();
                for (const auto& a : e.args)
                    if (a.name == "cap")
                        c.chan->cap = (size_t)eval(*a.value, env).i;
                return c;
            }

            // same construction when parsed as Call around `New chan[..]`
            if (e.lhs->kind == ast::ExKind::New &&
                e.lhs->newType->name.rfind("chan", 0) == 0) {
                Value c;
                c.k = VK::Chan;
                c.chan = std::make_shared<ChanImpl>();
                for (const auto& a : e.args)
                    if (a.name == "cap" && a.value)
                        c.chan->cap =
                            (size_t)(a.value->kind == ast::ExKind::Int
                                         ? parseIntText(a.value->text)
                                         : eval(*a.value, env).i);
                return c;
            }

            // sync.Atomic[T](v) / Atomic[T](v): generic element type
            if (e.lhs->kind == ast::ExKind::Index && e.lhs->lhs) {
                const ast::Expr* b = e.lhs->lhs.get();
                bool isAtomic =
                    (b->kind == ast::ExKind::Ident && b->text == "Atomic") ||
                    (b->kind == ast::ExKind::Member && b->text == "Atomic");
                if (isAtomic) {
                    int elem = 0;
                    const ast::Expr* tyArg = e.lhs->rhs.get();
                    if (tyArg && tyArg->kind == ast::ExKind::Ident) {
                        if (tyArg->text == "Bool" || tyArg->text == "bool")
                            elem = 1;
                        else if (tyArg->text == "Float" || tyArg->text == "float" ||
                                 tyArg->text == "f64" || tyArg->text == "f32")
                            elem = 2;
                    }
                    Value v = makeSync(VK::Atomic);
                    v.sync->elem = elem;
                    if (!e.args.empty() && e.args[0].value) {
                        Value init = eval(*e.args[0].value, env);
                        if (elem == 1) v.sync->ab.store(init.b);
                        else if (elem == 2)
                            v.sync->ad.store(init.k == VK::Int ? (double)init.i
                                                               : init.d);
                        else
                            v.sync->ai.store(init.k == VK::Float
                                                 ? (int64_t)init.d
                                                 : init.i);
                    }
                    return v;
                }
            }

            // heap struct: `new X(..)` may parse as Call around New with the
            // field args on the OUTER call
            if (e.lhs->kind == ast::ExKind::New &&
                structs_.count(e.lhs->newType->name))
                return makeHeapValue(e.lhs->newType->name, e.args, env);

            // enum constructor: Color.red(...) / Option.some(...)
            if (e.lhs->kind == ast::ExKind::Member && e.lhs->lhs &&
                e.lhs->lhs->kind == ast::ExKind::Ident) {
                const std::string& ename = e.lhs->lhs->text;
                if (!env->find(ename) && !funcs_.count(ename) &&
                    !structs_.count(ename) && enums_.count(ename)) {
                    bool variant = false;
                    for (const auto& v : enums_.at(ename)->variants)
                        if (v.name == e.lhs->text) { variant = true; break; }
                    if (variant)
                        return makeEnumV(ename, e.lhs->text, e.args, env,
                                         e.span.line, e.span.col);
                }
            }

            // struct literal construction: Circle(center: c, radius: r)
            if (e.lhs->kind == ast::ExKind::Ident) {
                const std::string& sname = e.lhs->text;
                const Value* bound = env->find(sname);
                bool marker = bound && bound->k == VK::Module &&
                              bound->typeName.rfind("__struct__:", 0) == 0;
                if ((marker || (!bound && !funcs_.count(sname))) &&
                    structs_.count(sname))
                    return makeStruct(sname, e.args, env);
            }

            std::vector<Value> pos;
            NamedArgs named;
            for (const auto& a : e.args) {
                if (a.name.empty()) pos.push_back(eval(*a.value, env));
                else named.emplace_back(a.name, eval(*a.value, env));
            }

            // method call
            if (e.lhs->kind == ast::ExKind::Member) {
                const Expr& m = *e.lhs;
                Value recv = eval(*m.lhs, env);
                if (m.nilSafe && recv.isNone()) return Value::none();
                // module-qualified type reference: `collections.HashMap(f:..)`
                if (recv.k == VK::Module && !m.nilSafe) {
                    Value mem = memberRead(recv, m.text, e.span.line, e.span.col);
                    if (mem.k == VK::Module &&
                        mem.typeName.rfind("__struct__:", 0) == 0)
                        return makeStruct(mem.typeName.substr(11), e.args, env);
                    if (mem.k == VK::Module &&
                        mem.typeName.rfind("__enum__:", 0) == 0)
                        return makeEnumV(mem.typeName.substr(9), m.text, e.args,
                                         env, e.span.line, e.span.col);
                }
                bool lval = m.lhs->kind == ast::ExKind::Ident ||
                            m.lhs->kind == ast::ExKind::Index ||
                            m.lhs->kind == ast::ExKind::Member;
                Value* ref = lval ? lvaluePtr(*m.lhs, env) : nullptr;
                bool wantSelf = ref != nullptr && recv.k == VK::Struct;
                Value selfOut;
                Value r = invokeMethod(std::move(recv), m.text, std::move(pos),
                                       std::move(named), env, e.span.line,
                                       e.span.col,
                                       wantSelf ? &selfOut : nullptr);
                if (wantSelf && selfOut.k == VK::Struct) *ref = selfOut;
                return r;
            }

            // plain callee
            if (e.lhs->kind == ast::ExKind::Ident) {
                const std::string& name = e.lhs->text;
                if (const Value* v = env->find(name)) {
                    if (v->k == VK::Module &&
                        v->typeName.rfind("__struct__:", 0) == 0)
                        return makeStruct(v->typeName.substr(11), e.args, env);
                    if (v->k == VK::Builtin && !named.empty() && !v->biParams.empty()) {
                        mapNamedIntoPos(v->biParams, pos, named);
                        named.clear();
                    }
                    return callValue(*v, std::move(pos), e.span.line, e.span.col);
                }
auto fi = funcs_.find(name);
                if (fi != funcs_.end()) {
                    // POWER_PLAN §2: calling an `async fn` schedules a task.
                    if (fi->second->isAsync && !fi->second->externDef) {
                        if (!named.empty()) {
                            std::vector<std::string> slots;
                            for (const auto& p : fi->second->params)
                                slots.push_back(p.name);
                            mapNamedIntoPos(slots, pos, named);
                        }
                        Value fv;
                        fv.k = VK::Fn;
                        fv.fn = fi->second;
                        fv.env = globals_;
                        return spawnTask(std::move(fv), std::move(pos));
                    }
                    CallFrameGuard guard(fi->second->name, e.span.line,
                                         e.span.col);
                    return runFunc(fi->second, std::move(pos), std::move(named),
                                   globals_);
                }
                if (structs_.count(name))
                    return makeStruct(name, e.args, env);
                panicHere("undefined variable '" + name + "'");
            }

Value cv = eval(*e.lhs, env);
            if (cv.k == VK::Fn && cv.fn) {
                if (cv.fn->isAsync && !cv.fn->externDef) {
                    if (!named.empty()) {
                        std::vector<std::string> slots;
                        for (const auto& p : cv.fn->params) slots.push_back(p.name);
                        mapNamedIntoPos(slots, pos, named);
                    }
                    return spawnTask(cv, std::move(pos));
                }
                CallFrameGuard guard(cv.fn->name, e.span.line, e.span.col);
                return runFunc(cv.fn, std::move(pos), std::move(named),
                               cv.env ? cv.env : globals_);
            }
            if ((cv.k == VK::Struct || cv.k == VK::Heap) &&
                hasStructMethod(cv, "call"))
                return invokeMethod(std::move(cv), "call", std::move(pos),
                                    std::move(named), env, e.span.line,
                                    e.span.col, nullptr);
            if (!named.empty() && cv.k == VK::Builtin && !cv.biParams.empty()) {
                mapNamedIntoPos(cv.biParams, pos, named);
            }
            return callValue(std::move(cv), std::move(pos), e.span.line,
                             e.span.col);
        }

        case ast::ExKind::Index: {
            Value obj = eval(*e.lhs, env);
            if (obj.k == VK::Weak) obj = lockHeap(obj);
            if (e.rhs->kind == ast::ExKind::Binary &&
                (e.rhs->op == ".." || e.rhs->op == "..=")) {
                int64_t lo = eval(*e.rhs->lhs, env).i;
                int64_t hi = e.rhs->rhs ? eval(*e.rhs->rhs, env).i : -1;
                return sliceOf(obj, lo, hi, e.rhs->op == "..=", 1);
            }
            Value idx = eval(*e.rhs, env);
            if (idx.k == VK::Slice) return sliceOfDescriptor(obj, idx);
            if (idx.k == VK::Ellipsis) return obj;
            switch (obj.k) {
                case VK::List:
                case VK::Tuple:
                    return (*obj.vec)[normIndex((int64_t)obj.vec->size(), idx.i)];
                case VK::Deque:
                    return (*obj.vec)[normIndex((int64_t)obj.vec->size(), idx.i)];
                case VK::Counter:
                    for (const auto& kv : *obj.map)
                        if (valuesEqual(kv.first, idx)) return kv.second;
                    return Value::integer(0);
                case VK::Dict:
                    for (const auto& kv : *obj.map)
                        if (valuesEqual(kv.first, idx)) return kv.second;
                    panicHere("dict key not found");
                case VK::Str:
                case VK::Bytes: {
                    size_t n = normIndex((int64_t)obj.s.size(), idx.i);
                    if (obj.k == VK::Bytes)
                        return Value::integer((unsigned char)obj.s[n]);
                    return Value::chr(decodeCharText(obj.s.substr(n, 1)));
                }
                case VK::ByteArray:
                case VK::View: {
                    std::string d = bytesData(obj);
                    size_t n = normIndex((int64_t)d.size(), idx.i);
                    return Value::integer((unsigned char)d[n]);
                }
                default: {
                    // Index trait lowering: g[i] calls user `index` method
                    if (obj.k == VK::Struct || obj.k == VK::Heap)
                        return invokeMethod(obj, "index", {idx}, {}, env,
                                            e.span.line, e.span.col, nullptr);
                    panicHere("value is not indexable");
                }
            }
        }

        case ast::ExKind::Slice: {
            Value obj = eval(*e.lhs, env);
            if (obj.k == VK::Weak) obj = lockHeap(obj);
            int64_t lo = 0, hi = -1, step = 1;
            if (!e.elems.empty() && e.elems[0]) lo = eval(*e.elems[0], env).i;
            if (e.elems.size() > 1 && e.elems[1]) hi = eval(*e.elems[1], env).i;
            if (e.elems.size() > 2 && e.elems[2]) step = eval(*e.elems[2], env).i;
            return sliceOf(obj, lo, hi, false, step);
        }

        case ast::ExKind::SafeIndex: {
            Value obj = eval(*e.lhs, env);
            if (obj.k == VK::Weak) obj = lockHeap(obj);
            if (obj.isNone()) return Value::none();
            if (e.rhs->kind == ast::ExKind::Binary &&
                (e.rhs->op == ".." || e.rhs->op == "..=")) {
                int64_t lo = eval(*e.rhs->lhs, env).i;
                int64_t hi = e.rhs->rhs ? eval(*e.rhs->rhs, env).i : -1;
                return sliceOf(obj, lo, hi, e.rhs->op == "..=", 1);
            }
            Value idx = eval(*e.rhs, env);
            if (idx.k == VK::Slice) return sliceOfDescriptor(obj, idx);
            if (idx.k == VK::Ellipsis) return obj;
            switch (obj.k) {
                case VK::List:
                case VK::Tuple:
                    return (*obj.vec)[normIndex((int64_t)obj.vec->size(), idx.i)];
                case VK::Deque:
                    return (*obj.vec)[normIndex((int64_t)obj.vec->size(), idx.i)];
                case VK::Counter:
                    for (const auto& kv : *obj.map)
                        if (valuesEqual(kv.first, idx)) return kv.second;
                    return Value::integer(0);
                case VK::Dict:
                    for (const auto& kv : *obj.map)
                        if (valuesEqual(kv.first, idx)) return kv.second;
                    panicHere("dict key not found");
                case VK::Str:
                case VK::Bytes: {
                    size_t n = normIndex((int64_t)obj.s.size(), idx.i);
                    if (obj.k == VK::Bytes)
                        return Value::integer((unsigned char)obj.s[n]);
                    return Value::chr(decodeCharText(obj.s.substr(n, 1)));
                }
                case VK::ByteArray:
                case VK::View: {
                    std::string d = bytesData(obj);
                    size_t n = normIndex((int64_t)d.size(), idx.i);
                    return Value::integer((unsigned char)d[n]);
                }
                default: {
                    if (obj.k == VK::Struct || obj.k == VK::Heap)
                        return invokeMethod(obj, "index", {idx}, {}, env,
                                            e.span.line, e.span.col, nullptr);
                    panicHere("value is not indexable");
                }
            }
        }

        case ast::ExKind::SafeCall: {
            Value cv = eval(*e.lhs, env);
            if (cv.isNone()) return Value::none();
            std::vector<Value> pos;
            NamedArgs named;
            for (const auto& a : e.args) {
                if (a.name.empty()) pos.push_back(eval(*a.value, env));
                else named.emplace_back(a.name, eval(*a.value, env));
            }
            if (!named.empty() && cv.k == VK::Builtin && !cv.biParams.empty()) {
                mapNamedIntoPos(cv.biParams, pos, named);
                named.clear();
            }
            if (cv.k == VK::Fn && cv.fn) {
                CallFrameGuard guard(cv.fn->name, e.span.line, e.span.col);
                return runFunc(cv.fn, std::move(pos), std::move(named),
                               cv.env ? cv.env : globals_);
            }
            return callValue(std::move(cv), std::move(pos), e.span.line,
                             e.span.col);
        }

        case ast::ExKind::Member: {
            Value recv = eval(*e.lhs, env);
            if (recv.k == VK::Weak) recv = lockHeap(recv);
            if (recv.isNone() && e.nilSafe) return Value::none();
            if (recv.k == VK::Module &&
                recv.typeName.rfind("__enum__:", 0) == 0) {
                std::string ename = recv.typeName.substr(9);
                auto ei = enums_.find(ename);
                bool unit = false;
                if (ei != enums_.end())
                    for (const auto& var : ei->second->variants)
                        if (var.name == e.text && var.payload.empty()) {
                            unit = true;
                            break;
                        }
                if (!unit)
                    panicHere("enum variant '" + e.text + "' must be called");
                return makeEnumV(ename, e.text, {}, env, e.span.line,
                                 e.span.col);
            }
            return memberRead(recv, e.text, e.span.line, e.span.col);
        }

        case ast::ExKind::Try: {
            if (e.blockTry) {
                auto evalBlockValue = [&](const std::vector<ast::StmtP>& body,
                                          Env blockEnv) -> Value {
                    if (body.empty()) return Value::none();
                    for (size_t i = 0; i < body.size(); ++i) {
                        const auto& st = body[i];
                        if (i + 1 == body.size() &&
                            st->kind == ast::StKind::ExprStmt &&
                            !st->exprs.empty())
                            return eval(*st->exprs[0], blockEnv);
                        exec(*st, blockEnv);
                    }
                    return Value::none();
                };
                try {
                    return evalBlockValue(e.blockBody, makeChild(env));
                } catch (const SignalRaise& sr) {
                    Env catchEnv = makeChild(env);
                    if (!e.catchParam.empty())
                        catchEnv->vars[e.catchParam] =
                            sr.errResult.payload.empty()
                                ? Value::none() : sr.errResult.payload[0];
                    return evalBlockValue(e.catchBody, catchEnv);
                }
            }
            Value v = eval(*e.lhs, env);
            if (v.k == VK::Result) {
                if (v.variant == "err") throw SignalRaise{v};
                return v.payload[0];
            }
            return v;
        }

        case ast::ExKind::Lambda: {
            Value f;
            f.k = VK::Fn;
            f.lam = &e;
            f.env = env;
            return f;
        }

        case ast::ExKind::Cond:
            return truthyValue(eval(*e.cond, env)) ? eval(*e.lhs, env)
                                              : eval(*e.rhs, env);

        case ast::ExKind::Comptime:
            // Validated as pure by the checker; evaluating it yields the same
            // compile-time constant.
            return e.lhs ? eval(*e.lhs, env) : Value::none();

        case ast::ExKind::ListComp:
        case ast::ExKind::SetComp:
        case ast::ExKind::Generator: {
            std::vector<Value> out;
            std::function<void(size_t, Env)> walk =
                [&](size_t ci, Env cenv) {
                    if (ci >= e.clauses.size()) {
                        const Expr& el = *e.elems[0];
                        if (el.kind == ast::ExKind::Spread) {
                            Value seq = eval(*el.lhs, cenv);
                            iterateSeq(
                                seq,
                                [&](Value& item, Env&) {
                                    out.push_back(item);
                                    return true;
                                },
                                cenv);
                        } else {
                            out.push_back(eval(el, cenv));
                        }
                        return;
                    }
                    const ast::CompClause& cl = e.clauses[ci];
                    if (cl.isFor) {
                        Value seq = eval(*cl.iter, cenv);
                        iterateSeq(
                            seq,
                            [&](Value& item, Env&) {
                                Env inner = makeChild(cenv);
                                bindPat(*cl.pat, item, inner);
                                walk(ci + 1, inner);
                                return true;
                            },
                            cenv);
                    } else {
                        if (truthyValue(eval(*cl.cond, cenv))) walk(ci + 1, cenv);
                    }
                };
            walk(0, makeChild(env));
            if (e.kind == ast::ExKind::Generator)
                return Value::tuple(std::move(out));
            if (e.kind == ast::ExKind::SetComp) return makeSet(std::move(out));
            return Value::list(std::move(out));
        }

        case ast::ExKind::DictComp: {
            Value d = Value::dict();
            std::function<void(size_t, Env)> walk =
                [&](size_t ci, Env cenv) {
                    if (ci >= e.clauses.size()) {
                        const Expr& el = *e.elems[0];
                        if (el.kind == ast::ExKind::Spread) {
                            Value src = eval(*el.lhs, cenv);
                            if (src.k == VK::Dict && src.map)
                                for (const auto& kv : *src.map)
                                    dictPutInPlace(d, kv.first, kv.second);
                        } else {
                            Value key = eval(el, cenv);
                            dictPutInPlace(d, std::move(key),
                                           e.value ? eval(*e.value, cenv)
                                                   : Value::none());
                        }
                        return;
                    }
                    const ast::CompClause& cl = e.clauses[ci];
                    if (cl.isFor) {
                        Value seq = eval(*cl.iter, cenv);
                        iterateSeq(
                            seq,
                            [&](Value& item, Env&) {
                                Env inner = makeChild(cenv);
                                bindPat(*cl.pat, item, inner);
                                walk(ci + 1, inner);
                                return true;
                            },
                            cenv);
                    } else {
                        if (truthyValue(eval(*cl.cond, cenv))) walk(ci + 1, cenv);
                    }
                };
            walk(0, makeChild(env));
            return d;
        }

        case ast::ExKind::Spread:
            // A Spread is folded by its enclosing display; if one is evaluated
            // directly, yield the operand unchanged.
            return e.lhs ? eval(*e.lhs, env) : Value::none();

        case ast::ExKind::List:
        case ast::ExKind::Set:
        case ast::ExKind::Tuple: {
            std::vector<Value> items;
            for (const auto& el : e.elems) {
                if (el->kind == ast::ExKind::Spread) {
                    Value seq = eval(*el->lhs, env);
                    iterateSeq(seq, [&](Value& item, Env&) {
                        items.push_back(item);
                        return true;
                    }, env);
                } else {
                    items.push_back(eval(*el, env));
                }
            }
            if (e.kind == ast::ExKind::Set) return makeSet(std::move(items));
            if (e.kind == ast::ExKind::Tuple) return Value::tuple(std::move(items));
            return Value::list(std::move(items));
        }

        case ast::ExKind::Dict: {
            Value d = Value::dict();
            for (const auto& pr : e.pairs) {
                if (pr.first && pr.first->kind == ast::ExKind::Spread) {
                    Value src = eval(*pr.first->lhs, env);
                    if (src.k == VK::Dict && src.map)
                        for (const auto& kv : *src.map)
                            dictPutInPlace(d, kv.first, kv.second);
                    continue;
                }
                Value key = eval(*pr.first, env);
                dictPutInPlace(d, std::move(key), eval(*pr.second, env));
            }
            return d;
        }

        case ast::ExKind::New: {
            auto si = structs_.find(e.newType->name);
            if (si == structs_.end() &&
                e.newType->name.rfind("chan", 0) == 0) {
                auto ch = std::make_shared<ChanImpl>();
                if (!e.args.empty()) {
                    const auto& a = e.args[0];
                    int64_t cap = 0;
                    if (a.value)
                        cap = a.value->kind == ast::ExKind::Int
                                  ? parseIntText(a.value->text)
                                  : eval(*a.value, env).i;
                    ch->cap = cap > 0 ? (size_t)cap : 0;
                }
                Value cv;
                cv.k = VK::Chan;
                cv.chan = std::move(ch);
                return cv;
            }
            if (si != structs_.end())
                return makeHeapValue(e.newType->name, e.args, env);
            panicHere("'new' of unknown struct '" + e.newType->name + "'");
        }

        case ast::ExKind::Cast: {
            Value v = eval(*e.lhs, env);
            const std::string& t = e.newType->name;
            if (t == "Str" || t == "str" || t == "String" || t == "string")
                return Value::str(toStr(v));
            int wb; bool wu;
            if (intNameBits(t, wb, wu)) {
                if (wb >= 64) {
                    if (v.k == VK::Float) return Value::integer((int64_t)v.d);
                    if (v.k == VK::Bool) return Value::integer(v.b ? 1 : 0);
                    if (v.k == VK::Char) return Value::integer((int64_t)v.ch);
                    if (v.k == VK::Decimal) return Value::integer(decToI64Trunc(v));
                    return v;
                }
                if (v.k == VK::Int) {
                    uint64_t mask = (1ull << wb) - 1;
                    return Value::integer((int64_t)((uint64_t)v.i & mask));
                }
            }
            if (isFloatTypeName(t))
                return Value::floating(v.k == VK::Int ? (double)v.i
                                                      : v.k == VK::Float ? v.d
                                                                         : 0.0);
            if (isBoolTypeName(t)) return Value::boolean(truthy(v));
            if (t == "Complex") {
                if (v.k == VK::Complex) return v;
                if (v.k == VK::Int || v.k == VK::Float || v.k == VK::Rational)
                    return fromCplx(toCplx(v));
                panicHere("invalid cast to 'Complex'");
            }
            if (t == "Decimal") {
                if (v.k == VK::Decimal) return v;
                if (v.k == VK::Int) return decFromSigned(std::to_string(v.i), 0);
                if (v.k == VK::Float) return decFromDouble(v.d);
                if (v.k == VK::Str) return decParse(v.s);
                if (v.k == VK::Rational)
                    return decDiv(decFromSigned(std::to_string(v.num), 0),
                                  decFromSigned(std::to_string(v.den), 0));
                panicHere("invalid cast to 'Decimal'");
            }
            if (t == "bytes") {
                if (v.k == VK::Bytes) return v;
                if (isBuffer(v)) {
                    Value b = Value::str(bytesData(v)); b.k = VK::Bytes; return b;
                }
                if (v.k == VK::Str) {
                    Value b = Value::str(v.s); b.k = VK::Bytes; return b;
                }
                if (v.k == VK::List) {
                    std::string s;
                    for (auto& e2 : *v.vec) s.push_back((char)(e2.i & 0xff));
                    Value b = Value::str(std::move(s)); b.k = VK::Bytes; return b;
                }
                panicHere("invalid cast to 'bytes'");
            }
            if (t == "bytearray") {
                if (v.k == VK::ByteArray) return v;
                if (isBuffer(v)) return Value::byteArray(bytesData(v));
                if (v.k == VK::Str) return Value::byteArray(v.s);
                if (v.k == VK::List) {
                    std::string s;
                    for (auto& e2 : *v.vec) s.push_back((char)(e2.i & 0xff));
                    return Value::byteArray(std::move(s));
                }
                panicHere("invalid cast to 'bytearray'");
            }
            if (t == "memoryview") {
                if (v.k == VK::View) return v;
                if (v.k == VK::ByteArray && v.bstr)
                    return Value::view(v.bstr, 0, v.bstr->size(), false);
                if (isBuffer(v)) {
                    auto buf = std::make_shared<std::string>(bytesData(v));
                    return Value::view(std::move(buf), 0, buf->size(), true);
                }
                panicHere("invalid cast to 'memoryview'");
            }
            if (v.k == VK::None && t == "none") return v;
            if (v.k != VK::None && !typeTestMatches(v, t))
                panicHere("invalid cast to '" + t + "'");
            return v;
        }

        case ast::ExKind::Match: {
            Value subj = e.lhs ? eval(*e.lhs, env) : Value::none();
            Value result = Value::none();
            bool matched = false;
            for (const auto& arm : e.matchArms) {
                Env armEnv = makeChild(env);
                if (!arm.pat || !matchPat(*arm.pat, subj, armEnv)) continue;
                if (arm.guard && !truthyValue(eval(*arm.guard, armEnv))) continue;
                // execute the arm; its trailing expression statement is the value.
                for (const auto& st : arm.body) {
                    if (st == arm.body.back() &&
                        st->kind == ast::StKind::ExprStmt &&
                        st->exprs.size() == 1)
                        result = eval(*st->exprs[0], armEnv);
                    else
                        exec(*st, armEnv);
                }
                matched = true;
                break;
            }
            return matched ? result : Value::none();
        }

        case ast::ExKind::AssignExpr: {
            // Walrus `(name := value)`: evaluate, store, and yield the value.
            Value v = e.rhs ? eval(*e.rhs, env) : Value::none();
            if (e.lhs) assignTo(*e.lhs, v, env);
            return v;
        }

        case ast::ExKind::Topic: {
            if (const Value* v = env->find(kPipeTopic)) return *v;
            panicHere("E-PIPE-TOPIC: '%' used outside a pipe");
        }

        case ast::ExKind::Pipe: {
            // Evaluate the input once and bind it as the topic for the body.
            // The topic lives in the current frame (not a fresh child), so a
            // pipe does not allocate an environment; the binding is saved and
            // restored to keep nested pipes correct. `%` is not a valid
            // identifier, so it cannot collide with a user binding.
            Value in = e.lhs ? eval(*e.lhs, env) : Value::none();
            auto& vars = env->vars;
            auto it = vars.find(kPipeTopic);
            const bool had = it != vars.end();
            Value saved = had ? it->second : Value();
            vars[kPipeTopic] = std::move(in);
            Value out = e.rhs ? eval(*e.rhs, env) : Value::none();
            if (had) vars[kPipeTopic] = std::move(saved);
            else vars.erase(kPipeTopic);
            return out;
        }

        case ast::ExKind::Coalesce:
            // `a ?? b`: short-circuit; only evaluate b when a is none.
            if (e.lhs) {
                Value l = eval(*e.lhs, env);
                if (!l.isNone()) return l;
            }
            return e.rhs ? eval(*e.rhs, env) : Value::none();
    }
    panicHere("internal: unhandled expression kind");
}

Value Interpreter::evalParallelDecoratorExpr(const Expr& e, Env env) {
    if (e.kind != ast::ExKind::Call || !e.lhs ||
        e.lhs->kind != ast::ExKind::Member || !e.lhs->lhs)
        return eval(e, env);
    const std::string& method = e.lhs->text;
    if (method == "collect" && e.lhs->lhs->kind == ast::ExKind::Call) {
        Value parallel = evalParallelDecoratorExpr(*e.lhs->lhs, env);
        std::vector<Value> pos;
        NamedArgs named;
        for (const auto& a : e.args) {
            if (a.name.empty()) pos.push_back(eval(*a.value, env));
            else named.emplace_back(a.name, eval(*a.value, env));
        }
        return invokeMethod(std::move(parallel), "collect", std::move(pos),
                            std::move(named), env, e.span.line, e.span.col,
                            nullptr);
    }
    if (method != "map" && method != "fold") return eval(e, env);

    Value receiver = eval(*e.lhs->lhs, env);
    bool alreadyParallel = receiver.k == VK::Struct &&
                           receiver.typeName == "ParIter";
    if (!alreadyParallel) {
        Value mod = loadModuleFile("pat.parallel");
        Value makePar = moduleMember(mod.typeName, "par_iter");
        receiver = callValue(std::move(makePar), {receiver},
                             e.span.line, e.span.col);
    }

    std::vector<Value> pos;
    NamedArgs named;
    for (const auto& a : e.args) {
        if (a.name.empty()) pos.push_back(eval(*a.value, env));
        else named.emplace_back(a.name, eval(*a.value, env));
    }
    // Ordinary collection syntax is `xs.fold(op, init)`, while ParIter's
    // internal reduction API takes `fold(identity_fn, op)`. Adapt only the
    // decorated ordinary-iterable form; an already-parallel iterator keeps
    // its native API unchanged.
    if (method == "fold" && !alreadyParallel && pos.size() == 2 &&
        (pos[0].k == VK::Fn || pos[0].k == VK::Builtin) &&
        pos[1].k != VK::Fn && pos[1].k != VK::Builtin) {
        Value initial = pos[1];
        Value op = pos[0];
        Value identity = biFn({}, [initial](std::vector<Value>&) {
            return initial;
        });
        pos.clear();
        pos.push_back(std::move(identity));
        pos.push_back(std::move(op));
    }
    return invokeMethod(std::move(receiver), method, std::move(pos),
                        std::move(named), env, e.span.line, e.span.col,
                        nullptr);
}

// ---------------------------------------------------------------------------
// helpers defined here, forward-declared above
// ---------------------------------------------------------------------------

static void mapNamedIntoPos(const std::vector<std::string>& slots,
                            std::vector<Value>& pos,
                            std::vector<std::pair<std::string, Value>>& named) {
    std::vector<Value> out(slots.size());
    std::vector<bool> filled(slots.size(), false);
    for (size_t si = 0; si < slots.size(); ++si) {
        for (size_t ni = 0; ni < named.size(); ++ni) {
            if (named[ni].first == slots[si]) {
                out[si] = std::move(named[ni].second);
                named.erase(named.begin() + (long)ni);
                filled[si] = true;
                break;
            }
        }
    }
    size_t pi = 0;
    for (size_t si = 0; si < slots.size(); ++si)
        if (!filled[si] && pi < pos.size()) out[si] = std::move(pos[pi++]);
    while (pi < pos.size()) out.push_back(std::move(pos[pi++]));
    pos = std::move(out);
}

static Value lockHeap(const Value& v) {
    auto sp = v.weak.lock();
    if (!sp) return Value::none();
    Value h;
    h.k = VK::Heap;
    h.heap = std::move(sp);
    return h;
}

static size_t normIndex(int64_t len, int64_t idx) {
    if (idx < 0) idx += len;
    if (idx < 0 || idx >= len) panicHere("index out of range");
    return (size_t)idx;
}

static Value sliceOfDescriptor(const Value& obj, const Value& descriptor) {
    if (descriptor.k != VK::Slice)
        panicHere("expected a slice descriptor");
    return sliceOf(obj, descriptor.sliceHasLo ? descriptor.lo : 0,
                   descriptor.sliceHasHi ? descriptor.hi : -1, false,
                   descriptor.sliceHasStep ? descriptor.step : 1);
}

static Value sliceOf(const Value& obj, int64_t lo, int64_t hi, bool incl,
                     int64_t step) {
    if (step <= 0) panicHere("negative slice step unsupported");
    int64_t len = 0;
    std::string buf;
    bool bufMode = false;
    switch (obj.k) {
        case VK::List:
        case VK::Tuple:
        case VK::Set:
        case VK::Deque:
            len = (int64_t)obj.vec->size();
            break;
        case VK::Str:
            len = (int64_t)obj.s.size();
            break;
        case VK::Bytes:
        case VK::ByteArray:
        case VK::View:
            buf = bytesData(obj);
            len = (int64_t)buf.size();
            bufMode = true;
            break;
        default:
            panicHere("cannot slice this value");
    }
    if (hi < 0) hi = len;               // open-ended sentinel
    else if (incl) hi += 1;
    if (lo < 0) lo += len;
    if (hi > len) hi = len;
    if (lo < 0) lo = 0;

    std::vector<Value> items;
    std::string chars;
    bool strMode = bufMode || obj.k == VK::Str;
    for (int64_t i = lo; i < hi; i += step) {
        if (bufMode) chars += buf[(size_t)i];
        else if (obj.k == VK::Str) chars += obj.s[(size_t)i];
        else items.push_back((*obj.vec)[(size_t)i]);
    }
    if (strMode) {
        Value r = Value::str(std::move(chars));
        if (obj.k == VK::Bytes) r.k = VK::Bytes;
        else if (obj.k == VK::ByteArray) r.k = VK::ByteArray;
        else if (obj.k == VK::View) {
            r.k = VK::View;
            r.bstr = std::make_shared<std::string>(r.s);
            r.voff = 0;
            r.vlen = r.s.size();
            r.vreadonly = obj.vreadonly;
        }
        return r;
    }
    if (obj.k == VK::Tuple) return Value::tuple(std::move(items));
    if (obj.k == VK::Set)   return makeSet(std::move(items));
    if (obj.k == VK::Deque) return Value::deque(std::move(items));
    return Value::list(std::move(items));
}

// ---------------------------------------------------------------------------
// calls
// ---------------------------------------------------------------------------

Value Interpreter::callValue(Value callee, std::vector<Value> args, int line,
                             int col) {
    if (g_currentTask && g_currentTask->aborted.load())
        throw SignalCancel{};
    switch (callee.k) {
        case VK::Builtin: {
            if (!callee.boundSelf.empty()) {
                std::vector<Value> full;
                full.reserve(callee.boundSelf.size() + args.size());
                for (const auto& s : callee.boundSelf) full.push_back(s);
                for (auto& a : args) full.push_back(std::move(a));
                return callee.bi(full);
            }
            return callee.bi(args);
        }
        case VK::Fn: {
            std::string name = callee.lam ? "<lambda>"
                              : (callee.fn ? callee.fn->name : "?");
            // POWER_PLAN §2: calling an `async fn` schedules a task and returns
            // its handle; `await` drives it to completion.
            if (callee.fn && callee.fn->isAsync && !callee.fn->externDef)
                return spawnTask(callee, std::move(args));
            if (callee.lam && callee.lam->isAsync)
                return spawnTask(callee, std::move(args));
            // POWER_PLAN §4.4: `@[par] fn` opts a pure synchronous function
            // into the shared parallel scheduler. The call remains
            // synchronous at the language boundary, so callers receive the
            // function result directly while the body runs on a worker.
            bool parallelFn = false;
            if (callee.fn) {
                for (const auto& d : callee.fn->decorators)
                    if (d.bracket && d.name == "par") {
                        parallelFn = true;
                        break;
                    }
            }
            if (parallelFn && !callee.fn->externDef) {
                Value task = spawnTask(callee, std::move(args));
                return awaitTask(task);
            }
            CallFrameGuard guard(std::move(name),
                                 line > 0 ? (uint32_t)line : 0,
                                 col > 0 ? (uint32_t)col : 0);
            if (callee.lam)
                return runLambda(callee.lam, std::move(args),
                                 callee.env ? callee.env : globals_);
            if (callee.fn)
                return runFunc(callee.fn, std::move(args), {},
                               callee.env ? callee.env : globals_);
            break;
        }
        default:
            break;
    }
    (void)line; (void)col;
    panicHere("value is not callable");
}

Value Interpreter::runFunc(const Stmt* fn, std::vector<Value> pos,
                           NamedArgs named, Env closure, Value* selfOut) {
    constexpr size_t kMaxCallDepth = 512;
    if (g_callDepth >= kMaxCallDepth)
        panicHere("call stack exhausted (maximum user call depth is 512)");
    ++g_callDepth;
    struct DepthGuard {
        ~DepthGuard() { --g_callDepth; }
    } depthGuard;

    // Generator calls are lazy: the first consumer request starts the body on
    // a dedicated producer stack, and each `yield` rendezvous with that
    // consumer through GeneratorState. A producer re-entering runFunc is
    // identified by the thread-local frame and executes the ordinary body.
    if (fn->isGenerator && !g_generatorProducer) {
        auto state = std::make_shared<GeneratorState>();
        state->worker = std::thread([this, fn, pos = std::move(pos),
                                     named = std::move(named), closure, state]() mutable {
            g_generatorProducer = state.get();
            try {
                (void)runFunc(fn, std::move(pos), std::move(named), closure);
                state->finish();
            } catch (...) {
                state->fail(std::current_exception());
            }
            g_generatorProducer = nullptr;
        });
        return Value::lazyGen(std::move(state));
    }
    Env fenv = makeChild(closure ? closure : globals_);
    const auto& ps = fn->params;

    long varIdx = -1;
    for (size_t pi = 0; pi < ps.size(); ++pi)
        if (ps[pi].variadic) varIdx = (long)pi;

    std::vector<bool> placed(ps.size(), false);

    // named arguments first
    for (auto& pr : named) {
        bool ok = false;
        for (size_t pi = 0; pi < ps.size(); ++pi) {
            if (ps[pi].name == pr.first && !placed[pi]) {
                fenv->vars[pr.first] = std::move(pr.second);
                placed[pi] = true;
                ok = true;
                break;
            }
        }
        if (!ok) panicHere("unknown parameter '" + pr.first + "'");
    }

    // positionals fill unset non-variadic slots in order
    size_t k = 0, slot = 0;
    while (k < pos.size() && slot < ps.size()) {
        if (placed[slot] || ps[slot].variadic) { ++slot; continue; }
        fenv->vars[ps[slot].name] = std::move(pos[k]);
        placed[slot] = true;
        ++k;
        ++slot;
    }
    if ((varIdx >= 0 && k < pos.size()) ||
        (varIdx >= 0 && !placed[(size_t)varIdx])) {
        std::vector<Value> extra;
        while (k < pos.size()) extra.push_back(std::move(pos[k++]));
        fenv->vars[ps[(size_t)varIdx].name] =
            placed[(size_t)varIdx]
                ? Value::none()
                : Value::list(std::move(extra));
        if (!placed[(size_t)varIdx]) placed[(size_t)varIdx] = true;
    } else if (k < pos.size()) {
        panicHere("too many positional arguments to '" + fn->name + "'");
    }

    // defaults / missing
    for (size_t pi = 0; pi < ps.size(); ++pi) {
        if (placed[pi]) continue;
        if (ps[pi].defaultValue)
            fenv->vars[ps[pi].name] = eval(*ps[pi].defaultValue, fenv);
        else if (ps[pi].variadic)
            fenv->vars[ps[pi].name] = Value::list();
        else
            panicHere("missing argument '" + ps[pi].name + "'");
    }

    std::thread::id tid = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lk(defersM_);
        defers_[tid].emplace_back();
    }
    auto runDefers = [&]() {
        std::vector<Deferred> mine;
        {
            std::lock_guard<std::mutex> lk(defersM_);
            auto it = defers_.find(tid);
            if (it == defers_.end() || it->second.empty()) return;
            mine = std::move(it->second.back());
            it->second.pop_back();
        }
        while (!mine.empty()) {
            Deferred d = std::move(mine.back());
            mine.pop_back();
            try {
                callValue(d.callee, d.args, 0, 0);
            } catch (...) {
            }
        }
    };

    Value ret = Value::none();
    std::vector<Value> genOut;
    const bool isGen = fn->isGenerator;
    const bool collectGen = isGen && !g_generatorProducer;
    if (collectGen) yieldSinks_.push_back(&genOut);
    try {
        // `async fn` bodies may contain `await`, which only the tree-walker
        // understands; never lower them to the VM/native fast paths.
        if (fn->isAsync)
            execBlock(fn->body, fenv);
        else if (const NativeBody* nb = nativeFuncFor(fn))
            ret = nativeRunBody(*nb, fenv, fn);
        else if (const vm::VmFunction* vf = vmFuncFor(fn))
            ret = vmRunBody(*vf, fenv);
        else
            execBlock(fn->body, fenv);
    } catch (SignalReturn& sr) {
        ret = std::move(sr.v);
        runDefers();
    } catch (SignalRaise& sraise) {
        runDefers();
        if (collectGen) yieldSinks_.pop_back();
        if (isResultRet(*fn)) {
            // POWER_PLAN §5.4: convert a propagated value into the payload
            // variant marked @[from] or @[source], mirroring thiserror's
            // generated From implementation. A second @[backtrace] field is
            // also populated when present, matching thiserror's source+
            // backtrace pair.
            if (fn->ret->generics.size() >= 2 &&
                !sraise.errResult.payload.empty()) {
                const auto& errorTy = fn->ret->generics[1];
                auto ei = errorTy ? enums_.find(errorTy->name) : enums_.end();
                if (ei != enums_.end()) {
                    for (const auto& var : ei->second->variants) {
                        size_t sourceIndex = var.payload.size();
                        size_t backtraceIndex = var.payload.size();
                        bool valid = !var.payload.empty() && var.payload.size() <= 2;
                        for (size_t i = 0; valid && i < var.payload.size(); ++i) {
                            bool source = false, backtrace = false;
                            for (const auto& d : var.payload[i].decorators) {
                                source = source || d.name == "from" || d.name == "source";
                                backtrace = backtrace || d.name == "backtrace";
                            }
                            if (source) {
                                if (sourceIndex != var.payload.size()) valid = false;
                                sourceIndex = i;
                            } else if (backtrace) {
                                if (backtraceIndex != var.payload.size()) valid = false;
                                backtraceIndex = i;
                            } else {
                                valid = false;
                            }
                        }
                        if (!valid || sourceIndex == var.payload.size()) continue;
                        Value wrapped = Value::enumV(errorTy->name, var.name);
                        wrapped.payload.resize(var.payload.size(), Value::none());
                        wrapped.payload[sourceIndex] =
                            std::move(sraise.errResult.payload[0]);
                        if (backtraceIndex != var.payload.size()) {
                            Value frames = Value::list();
                            for (const auto& frame : g_panicFrames)
                                frames.vec->push_back(Value::str(frame));
                            wrapped.payload[backtraceIndex] = std::move(frames);
                        }
                        sraise.errResult.payload[0] = std::move(wrapped);
                        break;
                    }
                }
            }
            // POWER_PLAN §5.4: a single-arg `result[T]` defaults E to
            // error.Error, so a non-Error payload reached via `raise`/`?` is
            // wrapped into an Error (caller can .context()/.chain() it, and the
            // raw value stays reachable as origin for downcast). Explicit-E
            // `result[T, E]` functions propagate E2 unchanged.
            if (fn->ret->generics.size() == 1 && sraise.errResult.k == VK::Result &&
                !sraise.errResult.payload.empty() &&
                !isPatError(sraise.errResult.payload[0])) {
                Value& p = sraise.errResult.payload[0];
                p = mkError(toStr(p), Value::none(), p);
            }
            return sraise.errResult;
        }
        throw;
    } catch (...) {
        runDefers();
        if (collectGen) yieldSinks_.pop_back();
        throw;
    }
    if (collectGen) yieldSinks_.pop_back();

    if (selfOut) {
        for (const auto& p : ps)
            if (p.name == "self" || p.selfParam) {
                auto it = fenv->vars.find(p.name);
                if (it != fenv->vars.end()) *selfOut = it->second;
                break;
            }
    }

    if (isGen) return Value::gen(std::move(genOut));
    if (isResultRet(*fn))
        // A result fn yields either a plain value (wrap it in ok) or an
        // already-constructed result -- `return ok(v)` / `return err(e)` /
        // `return inner()` -- which must pass through untouched, else the wrap
        // would nest as ok(ok(v)) / ok(err(e)).
        return ret.k == VK::Result ? std::move(ret)
                                   : Value::resultOk(std::move(ret));
    return ret;
}

Value Interpreter::runLambda(const Expr* lam, std::vector<Value> args,
                             Env closure) {
    constexpr size_t kMaxCallDepth = 512;
    if (g_callDepth >= kMaxCallDepth)
        panicHere("call stack exhausted (maximum user call depth is 512)");
    ++g_callDepth;
    struct DepthGuard {
        ~DepthGuard() { --g_callDepth; }
    } depthGuard;

    Env lenv = makeChild(closure ? closure : globals_);

    if (lam->isBlockClosure) {
        // block-bodied closure: bind positionally, fill defaults, execute the
        // statement block; `return v;` supplies the value (SignalReturn).
        const auto& cps = lam->closureParams;
        for (size_t i = args.size(); i-- > 0;) {
            if (i >= cps.size())
                panicHere("too many arguments to fn closure");
            lenv->vars[cps[i].name] = std::move(args[i]);
        }
        for (size_t i = args.size(); i < cps.size(); ++i) {
            const auto& p = cps[i];
            if (p.defaultValue)
                lenv->vars[p.name] = eval(*p.defaultValue, lenv);
            else
                panicHere("missing argument '" + p.name + "'");
        }
        Value ret = Value::none();
        try {
            execBlock(lam->lambdaBody, lenv);
        } catch (SignalReturn& sr) {
            ret = std::move(sr.v);
        }
        return ret;
    }

    const auto& lp = lam->lambdaParams;
    if (args.size() > lp.size()) panicHere("too many lambda arguments");
    if (args.size() < lp.size())
        panicHere("missing lambda argument");
    for (size_t i = 0; i < lp.size(); ++i)
        lenv->vars[lp[i]] = std::move(args[i]);
    return eval(*lam->rhs, lenv);
}

// ---------------------------------------------------------------------------
// methods & members
// ---------------------------------------------------------------------------

static std::string magicMethodCanonical(const std::string& name) {
    if (name.size() < 3 || name.rfind("__", 0) != 0) return name;
    size_t begin = 2;
    size_t end = name.size();
    if (end >= begin + 2 && name.compare(end - 2, 2, "__") == 0) end -= 2;
    if (begin >= end) return name;
    std::string out;
    for (size_t i = begin; i < end; ++i) {
        unsigned char c = static_cast<unsigned char>(name[i]);
        if (std::isupper(c) && i != begin) out += '_';
        out += static_cast<char>(std::tolower(c));
    }
    return out;
}

static std::vector<std::string> magicMethodCandidates(const std::string& name) {
    std::vector<std::string> out{name};
    std::string canonical = magicMethodCanonical(name);
    if (canonical != name) out.push_back(canonical);
    if (name.rfind("__", 0) != 0 && !canonical.empty()) {
        bool upper = true;
        std::string dunder;
        for (char c : canonical) {
            if (c == '_') { upper = true; continue; }
            dunder += upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
            upper = false;
        }
        out.push_back("__" + dunder);
        out.push_back("__" + canonical + "__");
        // Python's reflected protocol spells this family without the
        // separator (`__rmatmul__`), while Kirn's canonical helper is
        // `r_matmul`. Keep both spellings discoverable for trait dispatch.
        if (canonical.rfind("r_", 0) == 0)
            out.push_back("__r" + canonical.substr(2) + "__");
    }
    return out;
}

Value Interpreter::invokeMethod(Value obj, const std::string& name,
                                std::vector<Value> pos, NamedArgs named,
                                Env env, int line, int col, Value* selfOut) {
    (void)env;
    if (obj.k == VK::Weak) obj = lockHeap(obj);
    if (obj.k == VK::Heap && obj.heap &&
        (obj.heap->typeName == "box" || obj.heap->typeName == "rc" ||
         obj.heap->typeName == "arc" || obj.heap->typeName == "cell" ||
         obj.heap->typeName == "ref_cell")) {
        auto valueField = [&]() -> Value* {
            for (auto& f : obj.heap->fields) if (f.first == "value") return &f.second;
            return nullptr;
        };
        if (name == "borrow" || name == "borrow_mut") return obj;
        if (name == "get") { Value* p = valueField(); return p ? *p : Value::none(); }
        if (name == "clone") return obj;
        if (name == "set") {
            Value* p = valueField(); if (!p || pos.empty()) panicHere("smart pointer has no value");
            *p = pos[0]; return Value::none();
        }
        if (name == "into_inner") { Value* p = valueField(); return p ? *p : Value::none(); }
    }

    // Derived serde implementations are generated at the trait boundary even
    // when their bodies are supplied by the shared format-neutral codec. A
    // type reference is the receiver for Deserialize, so handle it before the
    // ordinary value/field method paths. This makes `User.deserialize(tree)`
    // the same generated operation as `user.serialize()` and avoids requiring
    // every format adapter to emit a duplicate implementation.
    if (obj.k == VK::Module &&
        (obj.typeName.rfind("__struct__:", 0) == 0 ||
         obj.typeName.rfind("__enum__:", 0) == 0) &&
        name == "deserialize" && pos.size() == 1) {
        std::string tn = obj.typeName.rfind("__struct__:", 0) == 0
                             ? obj.typeName.substr(11)
                             : obj.typeName.substr(9);
        // Prefer an explicit user implementation over the marker-only
        // derived bridge. This is the type-level counterpart of ordinary
        // value method dispatch below: `impl Deserialize for T` can provide a
        // custom decoder while `@[derive(Deserialize)]` remains the fallback.
        for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
            if (it->traitName != "Deserialize" || it->typeName != tn)
                continue;
            auto mi = it->methods.find("deserialize");
            if (mi != it->methods.end()) {
                return runFunc(mi->second, {obj, pos[0]}, {},
                               it->env ? it->env : globals_);
            }
        }
        bool derived = false;
        for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
            if (it->traitName == "Deserialize" && it->typeName == tn) {
                derived = true;
                break;
            }
        }
        if (derived) {
            Value codec = loadModuleFile("pat.codec");
            Value decoder = moduleMember(codec.typeName, "coerce_type");
            return callValue(std::move(decoder), {obj, pos[0]}, line, col);
        }
    }

    if (obj.k == VK::EnumV) {
        if (name == "to_int") {
            auto ei = enums_.find(obj.typeName);
            if (ei != enums_.end())
                for (size_t i = 0; i < ei->second->variants.size(); ++i)
                    if (ei->second->variants[i].name == obj.variant)
                        return Value::integer(static_cast<int64_t>(i));
            panicHere("enum '" + obj.typeName + "' variant '" + obj.variant +
                      "' has no discriminant");
        }
        if (name == "source" || name == "backtrace") {
            auto it = g_errDerivedEnums.find(obj.typeName);
            if (it != g_errDerivedEnums.end()) {
                for (const auto& var : it->second->variants) {
                    if (var.name != obj.variant) continue;
                    for (size_t i = 0; i < var.payload.size() &&
                                        i < obj.payload.size(); ++i) {
                        for (const auto& d : var.payload[i].decorators) {
                            if ((name == "source" &&
                                 (d.name == "source" || d.name == "from")) ||
                                (name == "backtrace" && d.name == "backtrace"))
                                return obj.payload[i];
                        }
                    }
                }
            }
            return Value::none();
        }
        for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
            if (it->typeName != obj.typeName) continue;
            if ((it->traitName == "Debug" && name == "debug") ||
                (it->traitName == "Repr" && name == "repr"))
                return Value::str(repr(obj));
            if (it->traitName == "Eq" && name == "eq")
                return Value::boolean(!pos.empty() && valEq(obj, pos[0]));
            if (it->traitName == "Hash" && name == "hash")
                return Value::integer((int64_t)std::hash<std::string>{}(repr(obj)));
            if (it->traitName == "Clone" && name == "clone") return obj;
            if (it->traitName == "Ord" && name == "cmp" && !pos.empty()) {
                if (valEq(obj, pos[0])) return Value::integer(0);
                return Value::integer(repr(obj) < repr(pos[0]) ? -1 : 1);
            }
        }
        panicHere("enum '" + obj.typeName + "' has no method '" + name + "'");
    }

    if (obj.k == VK::Struct || obj.k == VK::Heap) {
        const std::string& tn =
            obj.k == VK::Heap ? obj.heap->typeName : obj.typeName;
        // POWER_PLAN §5: pat.error's Error methods are native (no AST decl).
        if (isErrorStruct(tn)) {
            if (name == "chain") {
                std::vector<Value> out;
                const Value* cur = &obj;
                while (cur && isErrorStruct(cur->typeName)) {
                    out.push_back(Value::str(errorFieldStr(*cur, "msg")));
                    const Value* src = structField(*cur, "source");
                    cur = (src && isErrorStruct(src->typeName)) ? src : nullptr;
                }
                return Value::list(std::move(out));
            }
            if (name == "root_cause") {
                const Value* cur = &obj;
                while (cur && isErrorStruct(cur->typeName)) {
                    const Value* src = structField(*cur, "source");
                    if (src && isErrorStruct(src->typeName)) { cur = src; continue; }
                    break;
                }
                return (cur && isErrorStruct(cur->typeName)) ? *cur : obj;
            }
            if (name == "is" || name == "downcast") {
                bool down = (name == "downcast");
                std::string want = pos.empty() ? "" : toStr(pos[0]);
                const Value* origin = structField(obj, "origin");
                if (!origin) return down ? Value::none() : Value::boolean(false);
                std::string tn2 = typeName(*origin);
                bool match = tn2 == want || tn2.rfind(want + ".", 0) == 0 ||
                             want.rfind(tn2, 0) == 0;
                if (down) return match ? *origin : Value::none();
                return Value::boolean(match);
            }
            if (name == "backtrace") {
                const Value* bt = structField(obj, "backtrace");
                return bt ? *bt : Value::list();
            }
            if (name == "source") {
                const Value* source = structField(obj, "source");
                return source ? *source : Value::none();
            }
            panicHere("type '" + tn + "' has no method '" + name + "'");
        }
        const Stmt* method = nullptr;
        Env menv = globals_;
        const std::string cacheKey = tn + '\0' + name;
        {
            std::lock_guard<std::mutex> lock(methodCacheM_);
            auto cached = methodCache_.find(cacheKey);
            if (cached != methodCache_.end()) {
                method = cached->second.method;
                if (cached->second.env) menv = cached->second.env;
            }
        }
        if (!method) {
            auto candidates = magicMethodCandidates(name);
            auto si = structs_.find(tn);
            if (si != structs_.end()) {
                for (const auto& m : si->second->body)
                    if (m->kind == ast::StKind::FuncDef &&
                        std::find(candidates.begin(), candidates.end(), m->name) != candidates.end()) {
                        method = m.get(); break;
                    }
                if (method) {
                    auto se = structEnv_.find(tn);
                    if (se != structEnv_.end() && se->second) menv = se->second;
                }
            }
            if (!method) {
                for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
                    if (it->typeName != tn) continue;
                    for (const auto& candidate : candidates) {
                        auto mi = it->methods.find(candidate);
                        if (mi == it->methods.end()) continue;
                        method = mi->second;
                        if (it->env) menv = it->env;
                        break;
                    }
                    if (method) break;
                    // A derived serde impl may be marker-only. In that case use
                    // the default method supplied by the Serialize/Deserialize
                    // trait declaration, just as a generated impl would.
                    auto ti = traits_.find(it->traitName);
                    if (ti != traits_.end() && ti->second) {
                        for (const auto& m : ti->second->body)
                            if (m->kind == ast::StKind::FuncDef &&
                                std::find(candidates.begin(), candidates.end(), m->name) != candidates.end()) {
                                method = m.get();
                                if (it->env) menv = it->env;
                                break;
                            }
                    }
                    if (method) break;
                }
            }
            if (method) {
                std::lock_guard<std::mutex> lock(methodCacheM_);
                methodCache_[cacheKey] = MethodCacheEntry{method, menv};
            }
        }
        if (!method) {
            for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
                if (it->typeName != tn || it->traitName != "Serialize" ||
                    name != "serialize")
                    continue;
                Value codec = loadModuleFile("pat.codec");
                Value encoder = moduleMember(codec.typeName, "enc_tree");
                return callValue(std::move(encoder), {obj}, line, col);
            }
        }
        if (!method) {
            for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
                if (it->typeName != tn) continue;
                if ((it->traitName == "Debug" && name == "debug") ||
                    (it->traitName == "Repr" && name == "repr"))
                    return Value::str(repr(obj));
                if (it->traitName == "Eq" && name == "eq")
                    return Value::boolean(!pos.empty() && valEq(obj, pos[0]));
                if (it->traitName == "Hash" && name == "hash")
                    return Value::integer((int64_t)std::hash<std::string>{}(repr(obj)));
                if (it->traitName == "Clone" && name == "clone") {
                    // Value fields are immutable handles by default; clone the
                    // outer value so the derived operation never aliases a
                    // mutable struct's field vector.
                    if (obj.k == VK::Struct) {
                        Value copy = Value::structV(obj.typeName);
                        copy.fields = obj.fields;
                        return copy;
                    }
                    return obj;
                }
                if (it->traitName == "Ord" && name == "cmp" && !pos.empty()) {
                    if (valEq(obj, pos[0])) return Value::integer(0);
                    return Value::integer(repr(obj) < repr(pos[0]) ? -1 : 1);
                }
            }
        }
        if (!method)
            panicHere("type '" + tn + "' has no method '" + name + "'");
        std::vector<Value> full;
        full.reserve(1 + pos.size());
        full.push_back(obj);
        for (auto& v : pos) full.push_back(std::move(v));
        // POWER_PLAN §2: an async method schedules a task (self is arg 0).
        if (method->isAsync && !method->externDef) {
            Value fv;
            fv.k = VK::Fn;
            fv.fn = method;
            fv.env = menv;
            return spawnTask(std::move(fv), std::move(full));
        }
        auto wrapped = methodDecorators_.find(method);
        if (wrapped != methodDecorators_.end())
            return callValue(wrapped->second, std::move(full), line, col);
        CallFrameGuard guard(method->name, line, col);
        return runFunc(method, std::move(full), std::move(named), menv,
                       selfOut);
    }

    Value b = memberRead(obj, name, line, col);
    if (b.k != VK::Builtin)
        panicHere("'" + name + "' is not callable");
    if (!named.empty() && !b.biParams.empty()) {
        mapNamedIntoPos(b.biParams, pos, named);
        named.clear();
    }
    return callValue(std::move(b), std::move(pos), line, col);
}

Value Interpreter::memberRead(const Value& obj, const std::string& name,
                              int line, int col) {
    (void)line;
    (void)col;
    auto bind = [&](std::vector<std::string> params, BuiltinFn fn) {
        Value b;
        b.k = VK::Builtin;
        b.biParams = std::move(params);
        b.boundSelf.push_back(obj);
        b.bi = std::move(fn);
        return b;
    };
    auto bigOf = [](const Value& v) -> bignum::Big {
        if (v.k == VK::BigInt) {
            bignum::Big b;
            b.neg = v.neg;
            if (v.limbs) b.limbs = *v.limbs;
            return b;
        }
        if (v.k == VK::Int) return bignum::fromI64(v.i);
        panicHere("expected an int or bigint");
        return {};
    };
    auto bigVal = [](bignum::Big b) -> Value {
        Value v;
        v.k = VK::BigInt;
        v.neg = b.neg;
        v.limbs = std::make_shared<std::vector<uint64_t>>(std::move(b.limbs));
        return v;
    };
    auto hashSelf = [&](void) -> uint64_t { (void)obj; return 0; };
    (void)hashSelf;

    // field access on struct values and heap objects (locks weak refs)
    {
        Value self = obj;
        if (self.k == VK::Weak) self = lockHeap(self);
        if (self.k == VK::Struct || self.k == VK::Heap) {
            // Interval stores its schedule in shared state so async ticks can
            // commit only after their timer wait completes.
            if (self.typeName == "Interval" &&
                (name == "next_ms" || name == "period_ms" ||
                 name == "behaviour")) {
                if (const Value* state = structField(self, "state"))
                    if (const Value* value = dictField(*state, name))
                        return *value;
            }
            const std::vector<std::pair<std::string, Value>>& fs =
                self.k == VK::Heap ? self.heap->fields : self.fields;
            for (const auto& f : fs)
                if (f.first == name) return f.second;
        }
    }

    if (obj.k == VK::Heap && obj.heap &&
        (obj.heap->typeName == "box" || obj.heap->typeName == "rc" ||
         obj.heap->typeName == "arc" || obj.heap->typeName == "cell" ||
         obj.heap->typeName == "ref_cell")) {
        if (name == "get" || name == "borrow" || name == "borrow_mut")
            return bind({}, [](std::vector<Value>& a) { return a[0]; });
        if (name == "clone") return bind({}, [](std::vector<Value>& a) { return a[0]; });
        if (name == "set") return bind({"value"}, [](std::vector<Value>& a) {
            for (auto& f : a[0].heap->fields) if (f.first == "value") { f.second = a[1]; return Value::none(); }
            panicHere("smart pointer has no value");
        });
        if (name == "into_inner") return bind({}, [](std::vector<Value>& a) {
            for (auto& f : a[0].heap->fields) if (f.first == "value") return f.second;
            return Value::none();
        });
    }

    // POWER_PLAN §5.1: anyhow-style Context for optional values. Optional
    // values are represented directly (none or the contained value), so this
    // protocol is installed before the value-kind dispatch. The checker only
    // exposes it for an optional-typed receiver.
    bool optionalContextValue = obj.k != VK::Result &&
        !(obj.k == VK::Struct && isErrorStruct(obj.typeName)) &&
        !(obj.k == VK::Heap && obj.heap && isErrorStruct(obj.heap->typeName));
    if (optionalContextValue && name == "context")
        return bind({"ctx"}, [](std::vector<Value>& a) -> Value {
            std::string ctx = a.size() > 1 ? toStr(a[1]) : "";
            if (!a.empty() && a[0].k == VK::None)
                return Value::resultErr(mkError(ctx, Value::none(), Value::none()));
            return Value::resultOk(a.empty() ? Value::none() : a[0]);
        });

    // Option[T] is represented as none or the contained Value. For scalar and
    // ordinary struct payloads, expose the Rust-style combinators here; lists,
    // generators, and results keep their dedicated container protocols below.
    bool optionPayload = obj.k == VK::Bool || obj.k == VK::Int ||
                         obj.k == VK::Float || obj.k == VK::Char ||
                         obj.k == VK::Str || obj.k == VK::BigInt ||
                         obj.k == VK::Rational || obj.k == VK::Complex ||
                         obj.k == VK::Decimal || obj.k == VK::Struct ||
                         obj.k == VK::Heap || obj.k == VK::Tuple;
    if (obj.k != VK::Result && (optionPayload || obj.k == VK::None)) {
        if (name == "is_some") return bind({}, [](std::vector<Value>& a) { return Value::boolean(a[0].k != VK::None); });
        if (name == "is_none") return bind({}, [](std::vector<Value>& a) { return Value::boolean(a[0].k == VK::None); });
        if (name == "unwrap") return bind({}, [](std::vector<Value>& a) { if (a[0].k == VK::None) panicHere("unwrap on none value"); return a[0]; });
        if (name == "unwrap_or_else") return bind({"f"}, [this](std::vector<Value>& a) { return a[0].k == VK::None ? callValue(a[1], {}, 0, 0) : a[0]; });
        if (name == "map_or") return bind({"default", "f"}, [this](std::vector<Value>& a) { return a[0].k == VK::None ? a[1] : callValue(a[2], {a[0]}, 0, 0); });
        if (name == "filter") return bind({"f"}, [this](std::vector<Value>& a) { return a[0].k == VK::None ? a[0] : (truthyValue(callValue(a[1], {a[0]}, 0, 0)) ? a[0] : Value::none()); });
        if (name == "zip") return bind({"other"}, [](std::vector<Value>& a) { return (a[0].k == VK::None || a[1].k == VK::None) ? Value::none() : Value::tuple({a[0], a[1]}); });
        if (name == "flatten") return bind({}, [](std::vector<Value>& a) { return a[0]; });
    }
    if (optionPayload && (name == "map" || name == "and_then"))
        return bind({"f"}, [this](std::vector<Value>& a) -> Value {
            return callValue(a[1], {a[0]}, 0, 0);
        });
    if (optionPayload && name == "unwrap_or")
        return bind({"default"}, [](std::vector<Value>& a) -> Value {
            return a[0];
        });
    if (optionPayload && name == "ok_or")
        return bind({"error"}, [](std::vector<Value>& a) -> Value {
            return Value::resultOk(a[0]);
        });
    if (optionalContextValue && name == "with_context")
        return bind({"f"}, [this](std::vector<Value>& a) -> Value {
            Value ctx = Value::none();
            if (a.size() > 1) ctx = callValue(a[1], {}, 0, 0);
            if (!a.empty() && a[0].k == VK::None)
                return Value::resultErr(mkError(toStr(ctx), Value::none(), Value::none()));
            return Value::resultOk(a.empty() ? Value::none() : a[0]);
        });

    switch (obj.k) {
        case VK::None:
            if (name == "map" || name == "and_then")
                return bind({"f"}, [](std::vector<Value>&) -> Value {
                    return Value::none();
                });
            if (name == "unwrap_or")
                return bind({"default"}, [](std::vector<Value>& a) -> Value {
                    return a.size() > 1 ? a[1] : Value::none();
                });
            if (name == "ok_or")
                return bind({"error"}, [](std::vector<Value>& a) -> Value {
                    return Value::resultErr(a.size() > 1 ? a[1] : Value::none());
                });
            panicHere("cannot read '" + name + "' from none");

        case VK::Module:
            if ((obj.typeName.rfind("__struct__:", 0) == 0 ||
                 obj.typeName.rfind("__enum__:", 0) == 0) &&
                name == "deserialize") {
                std::string tn = obj.typeName.rfind("__struct__:", 0) == 0
                                     ? obj.typeName.substr(11)
                                     : obj.typeName.substr(9);
                for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
                    if (it->traitName != "Deserialize" || it->typeName != tn)
                        continue;
                    return bind({"data"}, [this, obj](std::vector<Value>& a) {
                        Value codec = loadModuleFile("pat.codec");
                        Value decoder = moduleMember(codec.typeName, "coerce_type");
                        Value data = a.size() > 1 ? a[1] : Value::none();
                        return callValue(std::move(decoder), {obj, data}, 0, 0);
                    });
                }
            }
            if ((obj.typeName.rfind("__struct__:", 0) == 0 ||
                 obj.typeName.rfind("__enum__:", 0) == 0) &&
                name == "default") {
                std::string tn = obj.typeName.rfind("__struct__:", 0) == 0
                                     ? obj.typeName.substr(11)
                                     : obj.typeName.substr(9);
                for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
                    if (it->traitName != "Default" || it->typeName != tn)
                        continue;
                    if (obj.typeName.rfind("__struct__:", 0) == 0) {
                        Value reflect = Value::module("reflect");
                        Value maker = moduleMember(reflect.typeName, "new");
                        return bind({}, [this, obj, maker](std::vector<Value>&) mutable {
                            return callValue(maker, {obj}, 0, 0);
                        });
                    }
                    auto ei = enums_.find(tn);
                    if (ei == enums_.end() || ei->second->variants.empty())
                        break;
                    Value out = Value::enumV(tn, ei->second->variants[0].name);
                    out.payload.resize(ei->second->variants[0].payload.size(),
                                       Value::none());
                    return bind({}, [out](std::vector<Value>&) { return out; });
                }
                // Enum type references share the `Enum.Variant` namespace;
                // accept the derived default directly after the impl scan so
                // the call-site constructor fast path cannot reinterpret
                // `Enum.default()` as a variant.
                if (obj.typeName.rfind("__enum__:", 0) == 0) {
                    auto ei = enums_.find(tn);
                    if (ei != enums_.end() && !ei->second->variants.empty()) {
                        Value out = Value::enumV(tn, ei->second->variants[0].name);
                        out.payload.resize(ei->second->variants[0].payload.size(),
                                           Value::none());
                        return bind({}, [out](std::vector<Value>&) { return out; });
                    }
                }
            }
            if (obj.typeName.rfind("__struct__:", 0) == 0 ||
                obj.typeName.rfind("__enum__:", 0) == 0)
                panicHere("type reference has no member '" + name + "'");
            return moduleMember(obj.typeName, name);

        case VK::Result: {
            bool isOk = obj.variant == "ok";
            if (name == "is_ok") return bind({}, [](std::vector<Value>& a) {
                return Value::boolean(a[0].variant == "ok");
            });
            if (name == "is_err") return bind({}, [](std::vector<Value>& a) {
                return Value::boolean(a[0].variant == "err");
            });
            if (name == "unwrap") {
                if (!isOk) panicHere("unwrap on err value");
                Value p = obj.payload.empty() ? Value::none() : obj.payload[0];
                return bind({}, [p](std::vector<Value>&) { return p; });
            }
            if (name == "unwrap_err") {
                if (isOk) panicHere("unwrap_err on ok value");
                Value p = obj.payload.empty() ? Value::none() : obj.payload[0];
                return bind({}, [p](std::vector<Value>&) { return p; });
            }
            if (name == "map")
                return bind({"f"}, [this, isOk](std::vector<Value>& a) -> Value {
                    if (!isOk) return a[0];
                    Value p = a[0].payload.empty() ? Value::none() : a[0].payload[0];
                    return Value::resultOk(callValue(a[1], {p}, 0, 0));
                });
            if (name == "and_then")
                return bind({"f"}, [this, isOk](std::vector<Value>& a) -> Value {
                    if (!isOk) return a[0];
                    Value p = a[0].payload.empty() ? Value::none() : a[0].payload[0];
                    return callValue(a[1], {p}, 0, 0);
                });
            if (name == "unwrap_or")
                return bind({"default"}, [](std::vector<Value>& a) -> Value {
                    if (a[0].variant == "ok" && !a[0].payload.empty())
                        return a[0].payload[0];
                    return a.size() > 1 ? a[1] : Value::none();
                });
            if (name == "unwrap_or_else") return bind({"f"}, [this](std::vector<Value>& a) {
                return (a[0].variant == "ok" && !a[0].payload.empty()) ? a[0].payload[0] : callValue(a[1], {}, 0, 0);
            });
            if (name == "expect" || name == "expect_err") return bind({"msg"}, [name](std::vector<Value>& a) {
                bool wantOk = name == "expect";
                if ((a[0].variant == "ok") != wantOk) panicHere(toStr(a[1]));
                return a[0].payload.empty() ? Value::none() : a[0].payload[0];
            });
            if (name == "map_err") return bind({"f"}, [this, isOk](std::vector<Value>& a) {
                if (isOk) return a[0];
                Value p = a[0].payload.empty() ? Value::none() : a[0].payload[0];
                return Value::resultErr(callValue(a[1], {p}, 0, 0));
            });
            if (name == "or_else") return bind({"f"}, [this, isOk](std::vector<Value>& a) {
                if (isOk) return a[0];
                Value p = a[0].payload.empty() ? Value::none() : a[0].payload[0];
                return callValue(a[1], {p}, 0, 0);
            });
            if (name == "ok")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].variant == "ok" && !a[0].payload.empty())
                        return a[0].payload[0];
                    return Value::none();
                });
            if (name == "err")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].variant == "err" && !a[0].payload.empty())
                        return a[0].payload[0];
                    return Value::none();
                });
            // POWER_PLAN §5.1: `.context(c)` / `.with_context(f)` push a cause
            // layer onto an err payload; ok passes through (anyhow Context).
            if (name == "context")
                return bind({"ctx"}, [](std::vector<Value>& a) {
                    return errorWithContext(a[0], a.size() > 1 ? toStr(a[1]) : "");
                });
            if (name == "with_context")
                return bind({"f"}, [this](std::vector<Value>& a) {
                    Value c = Value::none();
                    if (a.size() > 1) c = callValue(a[1], {}, 0, 0);
                    return errorWithContext(a[0], toStr(c));
                });
            break;
        }

        case VK::EnumV: {
            if (name == "source" || name == "backtrace") {
                auto derived = g_errDerivedEnums.find(obj.typeName);
                if (derived != g_errDerivedEnums.end()) {
                    for (const auto& var : derived->second->variants) {
                        if (var.name != obj.variant) continue;
                        for (size_t i = 0; i < var.payload.size() &&
                                            i < obj.payload.size(); ++i) {
                            for (const auto& d : var.payload[i].decorators) {
                                if ((name == "source" &&
                                     (d.name == "source" || d.name == "from")) ||
                                    (name == "backtrace" && d.name == "backtrace")) {
                                    Value payload = obj.payload[i];
                                    return bind({}, [payload](std::vector<Value>&) {
                                        return payload;
                                    });
                                }
                            }
                        }
                    }
                }
                return bind({}, [](std::vector<Value>&) {
                    return Value::none();
                });
            }
            auto ei = enums_.find(obj.typeName);
            if (ei != enums_.end())
                for (const auto& var : ei->second->variants) {
                    if (var.name != obj.variant) continue;
                    for (size_t i = 0;
                         i < var.payload.size() && i < obj.payload.size(); ++i)
                        if (var.payload[i].name == name)
                            return obj.payload[i];
                    break;
                }
            panicHere("enum variant has no field '" + name + "'");
        }

        case VK::Chan: {
            if (name == "send")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].chan->send(a.size() > 1 ? a[1] : Value::none());
                    return Value::none();
                });
            if (name == "recv")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto s = a[0].chan->recv();
                    if (!s.got) panicHere("recv on closed channel");
                    return s.v;
                });
            if (name == "try_recv")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto s = a[0].chan->tryRecv();
                    if (!s.got) return Value::none();
                    return s.v;
                });
            if (name == "close")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].chan->close();
                    return Value::none();
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)a[0].chan->size());
                });
            break;
        }

        case VK::ThreadH:
            if (name == "join")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    // POWER_PLAN §4: a task handle's `join()` now yields the
                    // task's return value (previously `none`), which lets
                    // `pat.parallel` collect parallel results without `await`.
                    return awaitTask(a[0]);
                });
            if (name == "wait")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    // Structured shutdown waits for the underlying OS thread
                    // even when the public handle is already aborted.
                    if (a.empty() || a[0].k != VK::ThreadH || !a[0].thread)
                        return Value::none();
                    auto t = a[0].thread;
                    {
                        std::unique_lock<std::mutex> lk(t->m);
                        if (!t->done)
                            t->cv.wait(lk, [&] { return t->done; });
                    }
                    joinThreadOnce(t);
                    return Value::none();
                });
            if (name == "is_finished")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a.empty() || a[0].k != VK::ThreadH || !a[0].thread)
                        return Value::boolean(true);
                    auto t = a[0].thread;
                    std::lock_guard<std::mutex> lk(t->m);
                    return Value::boolean(t->done || t->aborted);
                });
            if (name == "abort")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (!a.empty() && a[0].k == VK::ThreadH && a[0].thread) {
                        a[0].thread->aborted = true;
                        a[0].thread->cv.notify_all();
                        notifySelectWaiters();
                    }
                    return Value::none();
                });
            if (name == "is_aborted")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::boolean(
                        !a.empty() && a[0].k == VK::ThreadH && a[0].thread &&
                        a[0].thread->aborted.load());
                });
            break;

        case VK::File:
            if (name == "read")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    if (!a[0].file || a[0].file->closed)
                        panicHere("read on closed file");
                    std::ifstream f(a[0].file->path, std::ios::binary);
                    if (!f) panicHere("cannot open '" + a[0].file->path + "'");
                    f.seekg(a[0].file->position);
                    std::string data;
                    if (a.size() > 1 && a[1].k == VK::Int && a[1].i >= 0) {
                        data.resize((size_t)a[1].i);
                        f.read(data.data(), (std::streamsize)data.size());
                        data.resize((size_t)f.gcount());
                    } else {
                        data.assign(std::istreambuf_iterator<char>(f),
                                    std::istreambuf_iterator<char>());
                    }
                    a[0].file->position += (int64_t)data.size();
                    return Value::str(data);
                });
            if (name == "write")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    if (!a[0].file || a[0].file->closed)
                        panicHere("write on closed file");
                    if (a[0].file->mode == "r") panicHere("file is read-only");
                    std::fstream f(a[0].file->path,
                                   std::ios::binary | std::ios::in | std::ios::out);
                    if (!f) panicHere("cannot open '" + a[0].file->path + "'");
                    if (a[0].file->mode == "a" || a[0].file->mode == "a+")
                        f.seekp(0, std::ios::end);
                    else
                        f.seekp(a[0].file->position);
                    std::string data = toStr(a.size() > 1 ? a[1] : Value::str(""));
                    f.write(data.data(), (std::streamsize)data.size());
                    if (!f) panicHere("write failed '" + a[0].file->path + "'");
                    a[0].file->position = (int64_t)f.tellp();
                    return Value::none();
                });
            if (name == "write_w" || name == "write_a")
                return bind({"data"}, [name](std::vector<Value>& a) -> Value {
                    if (!a[0].file || a[0].file->closed)
                        panicHere("write on closed file");
                    std::ios::openmode mode = std::ios::binary |
                        (name == "write_w" ? std::ios::trunc : std::ios::app);
                    std::ofstream f(a[0].file->path, mode);
                    if (!f) panicHere("cannot open '" + a[0].file->path + "'");
                    std::string data = toStr(a.size() > 1 ? a[1] : Value::str(""));
                    f.write(data.data(), (std::streamsize)data.size());
                    return Value::none();
                });
            if (name == "truncate") return bind({"size"}, [](std::vector<Value>& a) -> Value {
                if (!a[0].file || a[0].file->closed)
                    panicHere("truncate on closed file");
                int64_t n = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                if (n < 0) panicHere("truncate size must be non-negative");
                std::error_code ec;
                std::filesystem::resize_file(a[0].file->path, (uintmax_t)n, ec);
                if (ec) panicHere("truncate '" + a[0].file->path + "': " + ec.message());
                if (a[0].file->position > n) a[0].file->position = n;
                return Value::none();
            });
            if (name == "seek") return bind({"offset", "whence"}, [](std::vector<Value>& a) -> Value {
                if (!a[0].file || a[0].file->closed) panicHere("seek on closed file");
                int64_t off = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                int64_t whence = a.size() > 2 && a[2].k == VK::Int ? a[2].i : 0;
                int64_t base = 0;
                if (whence == 1) base = a[0].file->position;
                else if (whence == 2) {
                    std::error_code ec;
                    base = (int64_t)std::filesystem::file_size(a[0].file->path, ec);
                    if (ec) panicHere("seek: " + ec.message());
                } else if (whence != 0) panicHere("seek whence must be 0, 1, or 2");
                if (base + off < 0) panicHere("seek before start of file");
                a[0].file->position = base + off;
                return Value::integer(a[0].file->position);
            });
            if (name == "tell") return bind({}, [](std::vector<Value>& a) -> Value {
                if (!a[0].file || a[0].file->closed) panicHere("tell on closed file");
                return Value::integer(a[0].file->position);
            });
            if (name == "close") return bind({}, [](std::vector<Value>& a) -> Value {
                if (a[0].file) a[0].file->closed = true;
                return Value::none();
            });
            break;

        case VK::Sqlite:
            if (name == "close")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed) return Value::none();
                    auto* db = static_cast<sqlite3*>(a[0].sqlite->db);
                    if (db) sqlite3_close(db);
                    a[0].sqlite->db = nullptr;
                    a[0].sqlite->closed = true;
                    return Value::none();
                });
            if (name == "exec")
                return bind({"sql"}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed)
                        panicHere("sqlite exec on closed connection");
                    auto* db = static_cast<sqlite3*>(a[0].sqlite->db);
                    char* error = nullptr;
                    std::string sql = toStr(a.size() > 1 ? a[1] : Value::str(""));
                    int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
                    if (rc != SQLITE_OK) {
                        std::string msg = error ? error : sqlite3_errmsg(db);
                        sqlite3_free(error);
                        panicHere("sqlite.exec: " + msg);
                    }
                    return Value::none();
                });
            if (name == "exec_params")
                return bind({"sql", "params"}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed)
                        panicHere("sqlite exec on closed connection");
                    auto* db = static_cast<sqlite3*>(a[0].sqlite->db);
                    std::string sql = toStr(a.size() > 1 ? a[1] : Value::str(""));
                    sqlite3_stmt* stmt = nullptr;
                    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
                        panicHere("sqlite.exec_params: " + std::string(sqlite3_errmsg(db)));
                    auto bindValue = [&](int index, const Value& v) {
                        int rc = SQLITE_ERROR;
                        if (v.k == VK::None) rc = sqlite3_bind_null(stmt, index);
                        else if (v.k == VK::Int) rc = sqlite3_bind_int64(stmt, index, v.i);
                        else if (v.k == VK::Float) rc = sqlite3_bind_double(stmt, index, v.d);
                        else if (v.k == VK::Bytes) rc = sqlite3_bind_blob(stmt, index, v.s.data(),
                                                                           (int)v.s.size(), SQLITE_TRANSIENT);
                        else rc = sqlite3_bind_text(stmt, index, toStr(v).c_str(), -1, SQLITE_TRANSIENT);
                        if (rc != SQLITE_OK) panicHere("sqlite.exec_params: parameter binding failed");
                    };
                    if (a.size() > 2 && a[2].k == VK::List && a[2].vec) {
                        for (size_t i = 0; i < a[2].vec->size(); ++i) bindValue((int)i + 1, (*a[2].vec)[i]);
                    }
                    int rc = sqlite3_step(stmt);
                    if (rc != SQLITE_DONE) {
                        std::string msg = sqlite3_errmsg(db); sqlite3_finalize(stmt);
                        panicHere("sqlite.exec_params: " + msg);
                    }
                    sqlite3_finalize(stmt);
                    return Value::integer(sqlite3_changes(db));
                });
            if (name == "query_params")
                return bind({"sql", "params"}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed)
                        panicHere("sqlite query on closed connection");
                    auto* db = static_cast<sqlite3*>(a[0].sqlite->db);
                    std::string sql = toStr(a.size() > 1 ? a[1] : Value::str(""));
                    sqlite3_stmt* stmt = nullptr;
                    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
                        panicHere("sqlite.query_params: " + std::string(sqlite3_errmsg(db)));
                    auto bindValue = [&](int index, const Value& v) {
                        int rc = SQLITE_ERROR;
                        if (v.k == VK::None) rc = sqlite3_bind_null(stmt, index);
                        else if (v.k == VK::Int) rc = sqlite3_bind_int64(stmt, index, v.i);
                        else if (v.k == VK::Float) rc = sqlite3_bind_double(stmt, index, v.d);
                        else if (v.k == VK::Bytes) rc = sqlite3_bind_blob(stmt, index, v.s.data(),
                                                                           (int)v.s.size(), SQLITE_TRANSIENT);
                        else rc = sqlite3_bind_text(stmt, index, toStr(v).c_str(), -1, SQLITE_TRANSIENT);
                        if (rc != SQLITE_OK) panicHere("sqlite.query_params: parameter binding failed");
                    };
                    if (a.size() > 2 && a[2].k == VK::List && a[2].vec) {
                        for (size_t i = 0; i < a[2].vec->size(); ++i) bindValue((int)i + 1, (*a[2].vec)[i]);
                    }
                    Value rows = Value::list();
                    int cols = sqlite3_column_count(stmt), rc;
                    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                        Value row = Value::tuple({});
                        for (int i = 0; i < cols; ++i) {
                            switch (sqlite3_column_type(stmt, i)) {
                                case SQLITE_INTEGER: row.vec->push_back(Value::integer(sqlite3_column_int64(stmt, i))); break;
                                case SQLITE_FLOAT: row.vec->push_back(Value::floating(sqlite3_column_double(stmt, i))); break;
                                case SQLITE_NULL: row.vec->push_back(Value::none()); break;
                                case SQLITE_BLOB: {
                                    const void* p = sqlite3_column_blob(stmt, i); int n = sqlite3_column_bytes(stmt, i);
                                    Value v = Value::str(std::string((const char*)p, (size_t)n)); v.k = VK::Bytes;
                                    row.vec->push_back(std::move(v)); break;
                                }
                                default: row.vec->push_back(Value::str((const char*)sqlite3_column_text(stmt, i))); break;
                            }
                        }
                        rows.vec->push_back(std::move(row));
                    }
                    if (rc != SQLITE_DONE) { std::string msg = sqlite3_errmsg(db); sqlite3_finalize(stmt); panicHere("sqlite.query_params: " + msg); }
                    sqlite3_finalize(stmt);
                    return rows;
                });
            if (name == "query")
                return bind({"sql"}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed)
                        panicHere("sqlite query on closed connection");
                    auto* db = static_cast<sqlite3*>(a[0].sqlite->db);
                    sqlite3_stmt* stmt = nullptr;
                    std::string sql = toStr(a.size() > 1 ? a[1] : Value::str(""));
                    int rc = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
                    if (rc != SQLITE_OK)
                        panicHere("sqlite.query: " + std::string(sqlite3_errmsg(db)));
                    Value rows = Value::list();
                    int cols = sqlite3_column_count(stmt);
                    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                        Value row = Value::tuple({});
                        for (int i = 0; i < cols; ++i) {
                            switch (sqlite3_column_type(stmt, i)) {
                                case SQLITE_INTEGER:
                                    row.vec->push_back(Value::integer(sqlite3_column_int64(stmt, i)));
                                    break;
                                case SQLITE_FLOAT:
                                    row.vec->push_back(Value::floating(sqlite3_column_double(stmt, i)));
                                    break;
                                case SQLITE_BLOB: {
                                    const void* data = sqlite3_column_blob(stmt, i);
                                    int size = sqlite3_column_bytes(stmt, i);
                                    Value v = Value::str(std::string(static_cast<const char*>(data),
                                                                     static_cast<size_t>(size)));
                                    v.k = VK::Bytes;
                                    row.vec->push_back(std::move(v));
                                    break;
                                }
                                case SQLITE_NULL:
                                    row.vec->push_back(Value::none());
                                    break;
                                default:
                                    row.vec->push_back(Value::str(reinterpret_cast<const char*>(
                                        sqlite3_column_text(stmt, i))));
                                    break;
                            }
                        }
                        rows.vec->push_back(std::move(row));
                    }
                    if (rc != SQLITE_DONE) {
                        std::string msg = sqlite3_errmsg(db);
                        sqlite3_finalize(stmt);
                        panicHere("sqlite.query: " + msg);
                    }
                    sqlite3_finalize(stmt);
                    return rows;
                });
            if (name == "changes")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed)
                        panicHere("sqlite changes on closed connection");
                    return Value::integer(sqlite3_changes(static_cast<sqlite3*>(a[0].sqlite->db)));
                });
            if (name == "last_insert_rowid")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sqlite || a[0].sqlite->closed)
                        panicHere("sqlite last_insert_rowid on closed connection");
                    return Value::integer(sqlite3_last_insert_rowid(
                        static_cast<sqlite3*>(a[0].sqlite->db)));
                });
            break;

        case VK::Arena:
            if (name == "alloc")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    // identity allocator: the value is "owned" by the arena.
                    // Track the requested byte count even though values are
                    // still managed by the interpreter's normal ownership.
                    if (a[0].arenaUsed && a.size() > 1 && a[1].k == VK::Int && a[1].i > 0)
                        *a[0].arenaUsed += static_cast<size_t>(a[1].i);
                    return a.size() > 1 ? a[1] : Value::none();
                });
            if (name == "free_all" || name == "reset")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].arenaUsed) *a[0].arenaUsed = 0;
                    return Value::none();
                });
            if (name == "used")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer(a[0].arenaUsed
                        ? static_cast<int64_t>(*a[0].arenaUsed) : 0);
                });
            break;

        // ---- M9: `sync` primitives -----------------------------------------
        case VK::Mutex: {
            if (name == "lock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].sync->m.lock();
                    return Value::none();
                });
            if (name == "unlock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].sync->m.unlock();
                    return Value::none();
                });
            if (name == "try_lock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (!a[0].sync->m.try_lock()) return Value::boolean(false);
                    return Value::boolean(true);
                });
            if (name == "locked")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    // A mutex already carries its synchronized lock state.
                    // Probe it instead of reading shadow state written by its
                    // owner without a common lock (which was a data race).
                    if (!a[0].sync->m.try_lock()) return Value::boolean(true);
                    a[0].sync->m.unlock();
                    return Value::boolean(false);
                });
            break;
        }

        case VK::RwMutex: {
            if (name == "lock" || name == "wlock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    std::unique_lock<std::mutex> lk(s->m);
                    s->cv.wait(lk, [&] { return !s->writer && s->readers == 0; });
                    s->writer = true;
                    return Value::none();
                });
            if (name == "unlock" || name == "wunlock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    { std::lock_guard<std::mutex> lk(s->m); s->writer = false; }
                    s->cv.notify_all();
                    return Value::none();
                });
            if (name == "rlock" || name == "rdlock" || name == "read_lock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    std::unique_lock<std::mutex> lk(s->m);
                    s->cv.wait(lk, [&] { return !s->writer; });
                    s->readers++;
                    return Value::none();
                });
            if (name == "runlock" || name == "r_unlock" || name == "read_unlock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    { std::lock_guard<std::mutex> lk(s->m); --s->readers; }
                    s->cv.notify_all();
                    return Value::none();
                });
            if (name == "try_lock")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    std::lock_guard<std::mutex> lk(s->m);
                    if (!s->writer && s->readers == 0) {
                        s->writer = true;
                        return Value::boolean(true);
                    }
                    return Value::boolean(false);
                });
            if (name == "try_rlock" || name == "try_read_lock") {
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    std::lock_guard<std::mutex> lk(s->m);
                    if (!s->writer) {
                        s->readers++;
                        return Value::boolean(true);
                    }
                    return Value::boolean(false);
                });
            }
            break;
        }

        case VK::WaitGroup: {
            if (name == "add")
                return bind({"n"}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    int64_t n = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 1;
                    {
                        std::lock_guard<std::mutex> lk(s->m);
                        s->count += n;
                    }
                    if (n <= 0) s->cv.notify_all();
                    return Value::none();
                });
            if (name == "done")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    {
                        std::lock_guard<std::mutex> lk(s->m);
                        --s->count;
                    }
                    s->cv.notify_all();
                    return Value::none();
                });
            if (name == "wait")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    std::unique_lock<std::mutex> lk(s->m);
                    s->cv.wait(lk, [&] { return s->count == 0; });
                    return Value::none();
                });
            if (name == "go")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto sync = a[0].sync;
                    Value f = a.size() > 1 ? a[1] : Value::none();
                    {
                        std::lock_guard<std::mutex> lk(sync->m);
                        sync->count++;
                    }
                    auto t = std::make_shared<ThreadImpl>();
                    {
                        std::lock_guard<std::mutex> lk(threadsM_);
                        threads_.push_back(t);
                    }
                    t->th = std::thread([this, f, sync]() {
                        try {
                            callValue(f, {}, 0, 0);
                        } catch (...) {
                        }
                        {
                            std::lock_guard<std::mutex> lk(sync->m);
                            --sync->count;
                        }
                        sync->cv.notify_all();
                    });
                    return Value::none();
                });
            break;
        }

        case VK::Once: {
            if (name == "do" || name == "call")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    {
                        std::unique_lock<std::mutex> lk(s->m);
                        // Like Go's sync.Once, concurrent callers return only
                        // after the winning function has completed.
                        s->cv.wait(lk, [&] { return !s->onceRunning; });
                        if (s->done) return Value::none();
                        s->onceRunning = true;
                    }
                    try {
                        if (a.size() > 1) callValue(a[1], {}, 0, 0);
                    } catch (...) {
                        {
                            std::lock_guard<std::mutex> lk(s->m);
                            // A panicking Once function is still consumed,
                            // matching sync.Once's no-retry guarantee.
                            s->done = true;
                            s->onceRunning = false;
                        }
                        s->cv.notify_all();
                        throw;
                    }
                    {
                        std::lock_guard<std::mutex> lk(s->m);
                        s->done = true;
                        s->onceRunning = false;
                    }
                    s->cv.notify_all();
                    return Value::none();
                });
            if (name == "done")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::lock_guard<std::mutex> lk(a[0].sync->m);
                    return Value::boolean(a[0].sync->done);
                });
            break;
        }

        case VK::Cond: {
            if (name == "wait")
                return bind({"mu"}, [](std::vector<Value>& a) -> Value {
                    if (a.size() < 2 || a[1].k != VK::Mutex)
                        panicHere("Cond.wait requires a Mutex");
                    std::unique_lock<std::mutex> lk(a[1].sync->m, std::adopt_lock);
                    a[0].sync->cv.wait(lk);
                    lk.release();              // caller keeps holding the Mutex
                    return Value::none();
                });
            if (name == "wait_timeout" || name == "wait_timeout_ms")
                return bind({"mu", "ms"}, [](std::vector<Value>& a) -> Value {
                    if (a.size() < 3 || a[1].k != VK::Mutex)
                        panicHere("Cond.wait_timeout requires a Mutex");
                    int64_t ms = 0;
                    if (a[2].k == VK::Int) ms = a[2].i;
                    else if (a[2].k == VK::Float) ms = (int64_t)a[2].d;
                    std::unique_lock<std::mutex> lk(a[1].sync->m, std::adopt_lock);
                    if (ms < 0) ms = 0;
                    auto res = a[0].sync->cv.wait_for(lk, std::chrono::milliseconds(ms));
                    lk.release();
                    return Value::boolean(res == std::cv_status::timeout);
                });
            if (name == "signal")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].sync->cv.notify_one();
                    return Value::none();
                });
            if (name == "broadcast")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].sync->cv.notify_all();
                    return Value::none();
                });
            break;
        }

        case VK::Barrier: {
            if (name == "wait") return bind({}, [](std::vector<Value>& a) {
                SyncImpl* s = a[0].sync.get(); std::unique_lock<std::mutex> lk(s->m);
                int generation = s->barrierGeneration;
                if (++s->barrierArrived == s->barrierParties) {
                    s->barrierArrived = 0;
                    ++s->barrierGeneration;
                    s->cv.notify_all();
                    return Value::none();
                }
                s->cv.wait(lk, [&] { return s->barrierGeneration != generation; });
                return Value::none();
            });
            break;
        }

        case VK::Semaphore: {
            if (name == "acquire" || name == "wait") return bind({}, [](std::vector<Value>& a) {
                SyncImpl* s = a[0].sync.get(); std::unique_lock<std::mutex> lk(s->m);
                s->cv.wait(lk, [&] { return s->semaphorePermits > 0; }); --s->semaphorePermits; return Value::none();
            });
            if (name == "release" || name == "signal") return bind({}, [](std::vector<Value>& a) {
                { std::lock_guard<std::mutex> lk(a[0].sync->m); ++a[0].sync->semaphorePermits; } a[0].sync->cv.notify_one(); return Value::none();
            });
            if (name == "available") return bind({}, [](std::vector<Value>& a) { std::lock_guard<std::mutex> lk(a[0].sync->m); return Value::integer(a[0].sync->semaphorePermits); });
            break;
        }

        case VK::Atomic: {
            auto loadVal = [](const Value& s) -> Value {
                if (s.sync->elem == 1) return Value::boolean(s.sync->ab.load());
                if (s.sync->elem == 2) return Value::floating(s.sync->ad.load());
                return Value::integer(s.sync->ai.load());
            };
            if (name == "load")
                return bind({}, [loadVal](std::vector<Value>& a) -> Value {
                    return loadVal(a[0]);
                });
            if (name == "store")
                return bind({"v"}, [](std::vector<Value>& a) -> Value {
                    if (a.size() < 2) return Value::none();
                    SyncImpl* s = a[0].sync.get();
                    if (a[1].k == VK::Bool) s->ab.store(a[1].b);
                    else if (a[1].k == VK::Float) s->ad.store(a[1].d);
                    else s->ai.store(a[1].i);
                    return Value::none();
                });
            if (name == "swap")
                return bind({"v"}, [loadVal](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    if (s->elem == 1)
                        return Value::boolean(s->ab.exchange(
                            a.size() > 1 ? a[1].b : false));
                    if (s->elem == 2)
                        return Value::floating(s->ad.exchange(
                            a.size() > 1 ? (a[1].k == VK::Int
                                                ? static_cast<double>(a[1].i)
                                                : a[1].d)
                                         : 0.0));
                    return Value::integer(s->ai.exchange(
                        a.size() > 1 ? a[1].i : 0));
                });
            if (name == "add" || name == "sub" || name == "fetch_add" ||
                name == "fetch_sub" || name == "inc" || name == "dec") {
                bool sub = (name == "sub" || name == "fetch_sub" ||
                            name == "dec");
                return bind({"d"}, [sub](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    if (s->elem == 2) {
                        double d = a.size() > 1
                                       ? (a[1].k == VK::Int ? (double)a[1].i
                                                            : a[1].d)
                                       : 1.0;
                        if (sub) d = -d;
                        double before = s->ad.load();
                        for (;;) {
                            double now = before + d;
                            if (s->ad.compare_exchange_weak(before, now))
                                return Value::floating(now);
                        }
                    }
                    int64_t d = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 1;
                    if (sub) d = -d;
                    return Value::integer(s->ai.fetch_add(d) + d);
                });
            }
            if (name == "compare_exchange" || name == "cas")
                return bind({"old", "new"}, [](std::vector<Value>& a) -> Value {
                    SyncImpl* s = a[0].sync.get();
                    if (s->elem == 2) {
                        double old = a.size() > 1 ? a[1].d : 0.0;
                        double nw = a.size() > 2 ? a[2].d : 0.0;
                        return Value::boolean(
                            s->ad.compare_exchange_strong(old, nw));
                    }
                    if (s->elem == 1) {
                        bool old = a.size() > 1 ? a[1].b : false;
                        bool nw = a.size() > 2 ? a[2].b : false;
                        return Value::boolean(s->ab.compare_exchange_strong(old, nw));
                    }
                    int64_t old = a.size() > 1 && a[1].k == VK::Int ? a[1].i : 0;
                    int64_t nw = a.size() > 2 && a[2].k == VK::Int ? a[2].i : 0;
                    return Value::boolean(s->ai.compare_exchange_strong(old, nw));
                });
            break;
        }

        default:
            break;
    }

    // containers ------------------------------------------------------------
    switch (obj.k) {
        case VK::List: {
            if (name == "iter")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::lazyGen(pullSource(a[0]));
                });
            if (name == "append")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].vec->push_back(a.size() > 1 ? a[1] : Value::none());
                    return Value::none();
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)a[0].vec->size());
                });
            if (name == "extend")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a.size() > 1 && (a[1].k == VK::List ||
                                         a[1].k == VK::Tuple)) {
                        a[0].vec->insert(a[0].vec->end(), a[1].vec->begin(),
                                         a[1].vec->end());
                    }
                    return Value::none();
                });
            if (name == "pop")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].vec->empty()) panicHere("pop from empty list");
                    Value back = a[0].vec->back();
                    a[0].vec->pop_back();
                    return back;
                });
            if (name == "shift")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].vec->empty()) panicHere("shift from empty list");
                    Value front = a[0].vec->front();
                    a[0].vec->erase(a[0].vec->begin());
                    return front;
                });
            if (name == "next")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    // next item (head) without consuming; none when empty
                    if (a[0].vec->empty()) return Value::none();
                    return (*a[0].vec)[0];
                });
            if (name == "fold")
                return bind({"f", "init"}, [this](std::vector<Value>& a) -> Value {
                    // xs.fold(f) folds right-to-left using xs[0] as the initial
                    // accumulator; xs.fold(f, init) starts from init.
                    const std::vector<Value>& v = *a[0].vec;
                    size_t i = 0;
                    Value acc;
                    if (a.size() > 2 && !a[2].isNone()) acc = a[2];
                    else {
                        if (v.empty())
                            panicHere("fold from empty list requires an initial value");
                        acc = v[0];
                        i = 1;
                    }
                    Value f = a[1];
                    for (; i < v.size(); ++i)
                        acc = callValue(f, {acc, v[i]}, 0, 0);
                    return acc;
                });
            if (name == "insert")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    size_t at = normIndex((int64_t)a[0].vec->size() + 1,
                                          a.size() > 1 ? a[1].i : 0);
                    if (at > a[0].vec->size()) at = a[0].vec->size();
                    a[0].vec->insert(a[0].vec->begin() + (long)at,
                                     a.size() > 2 ? a[2] : Value::none());
                    return Value::none();
                });
            if (name == "remove")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto& v = *a[0].vec;
                    const Value& target = a.size() > 1 ? a[1] : Value::none();
                    for (size_t i = 0; i < v.size(); ++i)
                        if (valEq(v[i], target)) {
                            Value gone = v[i];
                            v.erase(v.begin() + (long)i);
                            return gone;
                        }
                    panicHere("remove(): value not found");
                });
            if (name == "clear")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].vec->clear();
                    return Value::none();
                });
            if (name == "contains")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    const Value& needle = a.size() > 1 ? a[1] : Value::none();
                    for (const auto& el : *a[0].vec)
                        if (valEq(el, needle)) return Value::boolean(true);
                    return Value::boolean(false);
                });
            if (name == "index")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    const Value& needle = a.size() > 1 ? a[1] : Value::none();
                    for (size_t i = 0; i < a[0].vec->size(); ++i)
                        if (valEq((*a[0].vec)[i], needle))
                            return Value::integer((int64_t)i);
                    return Value::integer(-1);
                });
            if (name == "reverse")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::reverse(a[0].vec->begin(), a[0].vec->end());
                    return Value::none();
                });
            if (name == "join")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    std::string sep = a.size() > 1 ? toStr(a[1]) : "";
                    std::string out;
                    for (size_t i = 0; i < a[0].vec->size(); ++i) {
                        if (i) out += sep;
                        out += toStr((*a[0].vec)[i]);
                    }
                    return Value::str(out);
                });
            if (name == "filter")
                return bind({"pred"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value pred = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    view->pull = [this, source, pred](Value& out) mutable {
                        Value item;
                        while (source->next(item)) {
                            if (truthy(callValue(pred, {item}, 0, 0))) {
                                out = std::move(item);
                                return true;
                            }
                        }
                        return false;
                    };
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "map")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value fn = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    view->pull = [this, source, fn](Value& out) mutable {
                        Value item;
                        if (!source->next(item)) return false;
                        out = callValue(fn, {item}, 0, 0);
                        return true;
                    };
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "flat_map")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value fn = a[1];
                    auto inner = std::make_shared<GeneratorState>();
                    auto current = std::make_shared<std::shared_ptr<GeneratorState>>();
                    inner->pull = [this, source, fn, current](Value& out) mutable {
                        for (;;) {
                            if (*current && (*current)->next(out)) return true;
                            Value item;
                            if (!source->next(item)) return false;
                            *current = pullSource(callValue(fn, {item}, 0, 0));
                        }
                    };
                    inner->closer = [source, current] {
                        source->close();
                        if (*current) (*current)->close();
                    };
                    return Value::lazyGen(std::move(inner));
                });
            if (name == "take" || name == "skip" || name == "drop" ||
                name == "step_by")
                return bind({"n"}, [this, name](std::vector<Value>& a) -> Value {
                    if (a[1].k != VK::Int || a[1].i < 0)
                        panicHere(name + ": n must be non-negative");
                    auto source = pullSource(a[0]);
                    auto remaining = std::make_shared<int64_t>(a[1].i);
                    auto view = std::make_shared<GeneratorState>();
                    if (name == "take") {
                        view->pull = [source, remaining](Value& out) mutable {
                            if (*remaining == 0) return false;
                            if (!source->next(out)) { *remaining = 0; return false; }
                            --*remaining;
                            return true;
                        };
                    } else if (name == "skip" || name == "drop") {
                        auto skipped = std::make_shared<bool>(false);
                        view->pull = [source, remaining, skipped](Value& out) mutable {
                            if (!*skipped) {
                                Value discard;
                                while (*remaining > 0 && source->next(discard)) --*remaining;
                                *skipped = true;
                            }
                            return source->next(out);
                        };
                    } else {
                        if (a[1].i == 0)
                            panicHere("step_by: n must be positive");
                        auto step = std::make_shared<int64_t>(a[1].i);
                        view->pull = [source, step](Value& out) mutable {
                            if (!source->next(out)) return false;
                            Value discard;
                            for (int64_t i = 1; i < *step; ++i)
                                if (!source->next(discard)) break;
                            return true;
                        };
                    }
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "tap" || name == "peek")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value fn = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    view->pull = [this, source, fn](Value& out) mutable {
                        if (!source->next(out)) return false;
                        (void)callValue(fn, {out}, 0, 0);
                        return true;
                    };
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "par_iter" || name == "into_par_iter")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    Value mod = loadModuleFile("pat.parallel");
                    if (mod.k != VK::Module)
                        panicHere("list parallel iterator module is unavailable");
                    Value f = moduleMember(mod.typeName, "par_iter");
                    Value source = a.empty() ? Value::list() : a[0];
                    return callValue(f, {source}, 0, 0);
                });
            if (name == "par_iter_mut")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    Value mod = loadModuleFile("pat.parallel");
                    if (mod.k != VK::Module)
                        panicHere("list mutable parallel iterator module is unavailable");
                    Value f = moduleMember(mod.typeName, "par_iter_mut");
                    Value source = a.empty() ? Value::list() : a[0];
                    return callValue(f, {source}, 0, 0);
                });
            if (name == "sum")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    double acc = 0;
                    bool isInt = true;
                    for (const auto& el : *a[0].vec) {
                        if (el.k == VK::Int) acc += (double)el.i;
                        else if (el.k == VK::Float) {
                            acc += el.d;
                            isInt = false;
                        } else panicHere("sum(): non-numeric element");
                    }
                    return isInt ? Value::integer((int64_t)acc)
                                 : Value::floating(acc);
                });
            if (name == "sort")
                return bind({"key", "reverse"},
                            [this](std::vector<Value>& a) -> Value {
                                Value keyFn =
                                    a.size() > 1 && !a[1].isNone()
                                        ? a[1]
                                        : Value::none();
                                bool rev = a.size() > 2 && truthy(a[2]);
                                std::stable_sort(
                                    a[0].vec->begin(), a[0].vec->end(),
                                    [&](const Value& x, const Value& y) {
                                        Value kx = keyFn.k == VK::None
                                                       ? const_cast<Value&>(x)
                                                       : callValue(keyFn,
                                                                   {x}, 0, 0);
                                        Value ky = keyFn.k == VK::None
                                                       ? const_cast<Value&>(y)
                                                       : callValue(keyFn,
                                                                   {y}, 0, 0);
                                        return valLess(kx, ky);
                                    });
                                if (rev)
                                    std::reverse(a[0].vec->begin(),
                                                 a[0].vec->end());
return Value::none();
                             });
            break;
        }

        case VK::Gen: {
            if (name == "iter")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return a[0];
                });
            if (name == "next")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].genState) {
                        Value out;
                        return a[0].genState->next(out) ? out : Value::none();
                    }
                    if (a[0].vec && !a[0].vec->empty()) {
                        Value out = (*a[0].vec)[0];
                        a[0].vec->erase(a[0].vec->begin());
                        return out;
                    }
                    return Value::none();
                });
            if (name == "map")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value fn = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    view->pull = [this, source, fn](Value& out) mutable {
                        Value item;
                        if (!source->next(item)) return false;
                        out = callValue(fn, {item}, 0, 0);
                        return true;
                    };
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "filter")
                return bind({"pred"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value pred = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    view->pull = [this, source, pred](Value& out) mutable {
                        Value item;
                        while (source->next(item)) {
                            if (truthy(callValue(pred, {item}, 0, 0))) {
                                out = std::move(item);
                                return true;
                            }
                        }
                        return false;
                    };
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "flat_map")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value fn = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    auto current = std::make_shared<std::shared_ptr<GeneratorState>>();
                    view->pull = [this, source, fn, current](Value& out) mutable {
                        for (;;) {
                            if (*current && (*current)->next(out)) return true;
                            Value item;
                            if (!source->next(item)) return false;
                            *current = pullSource(callValue(fn, {item}, 0, 0));
                        }
                    };
                    view->closer = [source, current] {
                        source->close();
                        if (*current) (*current)->close();
                    };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "take" || name == "skip" || name == "drop" ||
                name == "step_by")
                return bind({"n"}, [this, name](std::vector<Value>& a) -> Value {
                    if (a[1].k != VK::Int || a[1].i < 0)
                        panicHere(name + ": n must be non-negative");
                    auto source = pullSource(a[0]);
                    auto remaining = std::make_shared<int64_t>(a[1].i);
                    auto view = std::make_shared<GeneratorState>();
                    if (name == "take") {
                        view->pull = [source, remaining](Value& out) mutable {
                            if (*remaining == 0) return false;
                            if (!source->next(out)) { *remaining = 0; return false; }
                            --*remaining;
                            return true;
                        };
                    } else if (name == "skip" || name == "drop") {
                        auto skipped = std::make_shared<bool>(false);
                        view->pull = [source, remaining, skipped](Value& out) mutable {
                            if (!*skipped) {
                                Value discard;
                                while (*remaining > 0 && source->next(discard)) --*remaining;
                                *skipped = true;
                            }
                            return source->next(out);
                        };
                    } else {
                        if (a[1].i == 0)
                            panicHere("step_by: n must be positive");
                        auto step = std::make_shared<int64_t>(a[1].i);
                        view->pull = [source, step](Value& out) mutable {
                            if (!source->next(out)) return false;
                            Value discard;
                            for (int64_t i = 1; i < *step; ++i)
                                if (!source->next(discard)) break;
                            return true;
                        };
                    }
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "tap" || name == "peek")
                return bind({"f"}, [this](std::vector<Value>& a) -> Value {
                    auto source = pullSource(a[0]);
                    Value fn = a[1];
                    auto view = std::make_shared<GeneratorState>();
                    view->pull = [this, source, fn](Value& out) mutable {
                        if (!source->next(out)) return false;
                        (void)callValue(fn, {out}, 0, 0);
                        return true;
                    };
                    view->closer = [source] { source->close(); };
                    return Value::lazyGen(std::move(view));
                });
            if (name == "collect" || name == "to_list")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    std::vector<Value> c;
                    if (a[0].genState) {
                        Value item;
                        while (a[0].genState->next(item)) c.push_back(item);
                    } else if (a[0].vec) {
                        c = *a[0].vec;
                    }
                    return Value::list(std::move(c));
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].genState) {
                        int64_t count = 0;
                        Value item;
                        while (a[0].genState->next(item)) ++count;
                        return Value::integer(count);
                    }
                    return Value::integer(a[0].vec ? (int64_t)a[0].vec->size() : 0);
                });
            if (name == "sum")
                return bind({}, [this](std::vector<Value>& a) -> Value {
                    Value acc = Value::integer(0), item;
                    auto source = pullSource(a[0]);
                    while (source->next(item)) numericAdd(acc, item);
                    return acc;
                });
            break;
        }

        case VK::Dict: {
            if (name == "keys")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> ks;
                    for (auto& kv : *a[0].map) ks.push_back(kv.first);
                    return Value::list(std::move(ks));
                });
            if (name == "values")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> vs;
                    for (auto& kv : *a[0].map) vs.push_back(kv.second);
                    return Value::list(std::move(vs));
                });
            if (name == "items")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> its;
                    for (auto& kv : *a[0].map)
                        its.push_back(Value::tuple({kv.first, kv.second}));
                    return Value::list(std::move(its));
                });
            if (name == "get")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    for (auto& kv : *a[0].map)
                        if (valEq(kv.first, a.size() > 1 ? a[1]
                                                         : Value::none()))
                            return kv.second;
                    return a.size() > 2 ? a[2] : Value::none();
                });
            if (name == "has" || name == "contains_key")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    for (auto& kv : *a[0].map)
                        if (valEq(kv.first, a.size() > 1 ? a[1]
                                                         : Value::none()))
                            return Value::boolean(true);
                    return Value::boolean(false);
                });
            if (name == "pop")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto& m = *a[0].map;
                    for (size_t i = 0; i < m.size(); ++i)
                        if (valEq(m[i].first,
                                  a.size() > 1 ? a[1] : Value::none())) {
                            Value gone = m[i].second;
                            m.erase(m.begin() + (long)i);
                            return gone;
                        }
                    return a.size() > 2 ? a[2] : Value::none();
                });
            if (name == "clear")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].map->clear();
                    return Value::none();
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)a[0].map->size());
                });
            if (name == "remove")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto& m = *a[0].map;
                    const Value& k = a.size() > 1 ? a[1] : Value::none();
                    for (size_t i = 0; i < m.size(); ++i)
                        if (valEq(m[i].first, k)) {
                            m.erase(m.begin() + (long)i);
                            return Value::none();
                        }
                    panicHere("dict.remove(): key not found");
                });
            if (name == "contains")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    const Value& k = a.size() > 1 ? a[1] : Value::none();
                    for (auto& kv : *a[0].map)
                        if (valEq(kv.first, k)) return Value::boolean(true);
                    return Value::boolean(false);
                });
            if (name == "setdefault")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto& m = *a[0].map;
                    const Value& k = a.size() > 1 ? a[1] : Value::none();
                    for (auto& kv : m)
                        if (valEq(kv.first, k)) return kv.second;
                    Value dv = a.size() > 2 ? a[2] : Value::none();
                    m.push_back({k, dv});
                    return dv;
                });
            if (name == "pop_item") return bind({}, [](std::vector<Value>& a) {
                if (a[0].map->empty()) panicHere("dict.pop_item(): empty dictionary");
                auto kv = a[0].map->back(); a[0].map->pop_back(); return Value::tuple({kv.first, kv.second});
            });
            if (name == "merge") return bind({}, [](std::vector<Value>& a) {
                if (a.size() < 2 || a[1].k != VK::Dict) panicHere("dict.merge(): expected a dict");
                Value out = Value::dict(); *out.map = *a[0].map;
                for (const auto& kv : *a[1].map) {
                    bool found = false;
                    for (auto& old : *out.map) if (valEq(old.first, kv.first)) { old.second = kv.second; found = true; break; }
                    if (!found) out.map->push_back(kv);
                }
                return out;
            });
            break;
        }

        case VK::Set: {
            if (name == "add" || name == "insert")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    const Value& nv = a.size() > 1 ? a[1] : Value::none();
                    for (auto& el : *a[0].vec)
                        if (valEq(el, nv)) return Value::none();
                    a[0].vec->push_back(nv);
                    return Value::none();
                });
            if (name == "remove")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto& v = *a[0].vec;
                    const Value& target = a.size() > 1 ? a[1] : Value::none();
                    for (size_t i = 0; i < v.size(); ++i)
                        if (valEq(v[i], target)) {
                            v.erase(v.begin() + (long)i);
                            return Value::none();
                        }
                    panicHere("set.remove(): value not found");
                });
            if (name == "contains")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    const Value& needle = a.size() > 1 ? a[1] : Value::none();
                    for (const auto& el : *a[0].vec)
                        if (valEq(el, needle)) return Value::boolean(true);
                    return Value::boolean(false);
                });
            if (name == "union")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> out = *a[0].vec;
                    if (a.size() < 2 || a[1].k != VK::Set)
                        panicHere("set.union(): expected a set");
                    for (auto& el : *a[1].vec) {
                        bool found = false;
                        for (auto& o : out)
                            if (valEq(o, el)) { found = true; break; }
                        if (!found) out.push_back(el);
                    }
                    return makeSet(std::move(out));
                });
            if (name == "intersection" || name == "difference")
                return bind({}, [name](std::vector<Value>& a) -> Value {
                    if (a.size() < 2 || a[1].k != VK::Set)
                        panicHere("set operation expects a set");
                    std::vector<Value> out;
                    for (const auto& el : *a[0].vec) {
                        bool found = false;
                        for (const auto& other : *a[1].vec)
                            if (valEq(el, other)) { found = true; break; }
                        if ((name == "intersection" && found) ||
                            (name == "difference" && !found))
                            out.push_back(el);
                    }
                    return makeSet(std::move(out));
                });
            if (name == "symmetric_difference") return bind({}, [](std::vector<Value>& a) {
                if (a.size() < 2 || a[1].k != VK::Set) panicHere("set operation expects a set");
                std::vector<Value> out;
                auto addMissing = [&](const Value& x, const Value& from) { for (const auto& y : *from.vec) if (valEq(x, y)) return; out.push_back(x); };
                for (const auto& x : *a[0].vec) addMissing(x, a[1]);
                for (const auto& x : *a[1].vec) addMissing(x, a[0]);
                return makeSet(std::move(out));
            });
            if (name == "is_subset" || name == "is_superset" || name == "is_disjoint") return bind({}, [name](std::vector<Value>& a) {
                if (a.size() < 2 || a[1].k != VK::Set) panicHere("set relation expects a set");
                const auto& left = name == "is_superset" ? *a[1].vec : *a[0].vec;
                const auto& right = name == "is_superset" ? *a[0].vec : *a[1].vec;
                if (name == "is_disjoint") { for (const auto& x : *a[0].vec) for (const auto& y : *a[1].vec) if (valEq(x, y)) return Value::boolean(false); return Value::boolean(true); }
                for (const auto& x : left) { bool found = false; for (const auto& y : right) if (valEq(x, y)) { found = true; break; } if (!found) return Value::boolean(false); }
                return Value::boolean(true);
            });
            if (name == "discard") return bind({}, [](std::vector<Value>& a) { auto& v = *a[0].vec; for (size_t i = 0; i < v.size(); ++i) if (valEq(v[i], a[1])) { v.erase(v.begin() + i); break; } return Value::none(); });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)a[0].vec->size());
                });
            break;
        }

        case VK::Deque: {
            auto trim = [](Value& d) {
                if (d.i >= 0 && (int64_t)d.vec->size() > d.i)
                    d.vec->erase(d.vec->begin(),
                                 d.vec->begin() + ((int64_t)d.vec->size() - d.i));
            };
            if (name == "maxlen")
                return obj.i >= 0 ? Value::integer(obj.i) : Value::none();
            if (name == "append" || name == "push_back" || name == "append_right")
                return bind({}, [trim](std::vector<Value>& a) -> Value {
                    a[0].vec->push_back(a.size() > 1 ? a[1] : Value::none());
                    trim(a[0]);
                    return Value::none();
                });
            if (name == "append_left" || name == "appendleft" ||
                name == "push_front")
                return bind({}, [trim](std::vector<Value>& a) -> Value {
                    a[0].vec->insert(a[0].vec->begin(),
                                     a.size() > 1 ? a[1] : Value::none());
                    trim(a[0]);
                    return Value::none();
                });
            if (name == "pop" || name == "pop_back" || name == "pop_right")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].vec->empty()) panicHere("pop from empty deque");
                    Value v = a[0].vec->back();
                    a[0].vec->pop_back();
                    return v;
                });
            if (name == "pop_left" || name == "popleft" || name == "pop_front")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].vec->empty()) panicHere("pop from empty deque");
                    Value v = a[0].vec->front();
                    a[0].vec->erase(a[0].vec->begin());
                    return v;
                });
            if (name == "extend" || name == "extend_right")
                return bind({}, [this, trim](std::vector<Value>& a) -> Value {
                    if (a.size() > 1)
                        iterateSeq(a[1], [&](Value& it, Env&) -> bool {
                            a[0].vec->push_back(it); trim(a[0]); return true;
                        }, globals_);
                    return Value::none();
                });
            if (name == "extend_left" || name == "extendleft")
                return bind({}, [this, trim](std::vector<Value>& a) -> Value {
                    std::vector<Value> xs;
                    if (a.size() > 1)
                        iterateSeq(a[1], [&](Value& it, Env&) -> bool {
                            xs.push_back(it); return true;
                        }, globals_);
                    for (auto& it : xs)
                        a[0].vec->insert(a[0].vec->begin(), it);
                    trim(a[0]);
                    return Value::none();
                });
            if (name == "rotate")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    auto& v = *a[0].vec;
                    int64_t n = a.size() > 1 ? a[1].i : 1;
                    if (!v.empty()) {
                        int64_t k = ((n % (int64_t)v.size()) + (int64_t)v.size()) %
                                    (int64_t)v.size();
                        std::rotate(v.begin(), v.end() - k, v.end());
                    }
                    return Value::none();
                });
            if (name == "clear")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].vec->clear(); return Value::none();
                });
            if (name == "reverse")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::reverse(a[0].vec->begin(), a[0].vec->end());
                    return Value::none();
                });
            if (name == "count")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    int64_t n = 0;
                    for (auto& it : *a[0].vec)
                        if (a.size() > 1 && valEq(it, a[1])) ++n;
                    return Value::integer(n);
                });
            if (name == "remove")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a.size() > 1)
                        for (size_t i = 0; i < a[0].vec->size(); ++i)
                            if (valEq((*a[0].vec)[i], a[1])) {
                                a[0].vec->erase(a[0].vec->begin() + i);
                                return Value::none();
                            }
                    panicHere("deque.remove(x): x not found");
                });
            if (name == "index")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a.size() > 1)
                        for (size_t i = 0; i < a[0].vec->size(); ++i)
                            if (valEq((*a[0].vec)[i], a[1]))
                                return Value::integer((int64_t)i);
                    return Value::integer(-1);
                });
            if (name == "copy")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::deque(*a[0].vec, a[0].i);
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)a[0].vec->size());
                });
            break;
        }

        case VK::Counter: {
            auto bump = [](Value& c, const Value& key, int64_t delta) {
                for (auto& kv : *c.map)
                    if (valEq(kv.first, key)) {
                        kv.second = Value::integer(kv.second.i + delta);
                        return;
                    }
                c.map->push_back({key, Value::integer(delta)});
            };
            if (name == "total")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    int64_t t = 0;
                    for (auto& kv : *a[0].map) t += kv.second.i;
                    return Value::integer(t);
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    int64_t n = 0;
                    for (auto& kv : *a[0].map)
                        if (kv.second.i != 0) ++n;
                    return Value::integer(n);
                });
            if (name == "get")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a.size() > 1)
                        for (auto& kv : *a[0].map)
                            if (valEq(kv.first, a[1])) return kv.second;
                    return Value::integer(0);
                });
            if (name == "elements")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> out;
                    for (auto& kv : *a[0].map)
                        for (int64_t n = 0; n < kv.second.i; ++n)
                            out.push_back(kv.first);
                    return Value::list(std::move(out));
                });
            if (name == "keys")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> out;
                    for (auto& kv : *a[0].map)
                        if (kv.second.i != 0) out.push_back(kv.first);
                    return Value::list(std::move(out));
                });
            if (name == "most_common")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<std::pair<Value, Value>> entries;
                    for (auto& kv : *a[0].map)
                        if (kv.second.i != 0) entries.push_back(kv);
                    std::stable_sort(entries.begin(), entries.end(),
                                     [](const std::pair<Value, Value>& x,
                                        const std::pair<Value, Value>& y) {
                                         return x.second.i > y.second.i;
                                     });
                    int64_t n = (a.size() > 1 && a[1].k == VK::Int)
                                    ? a[1].i : (int64_t)entries.size();
                    if (n >= 0 && (size_t)n < entries.size())
                        entries.erase(entries.begin() + (size_t)n, entries.end());
                    std::vector<Value> out;
                    for (auto& e : entries)
                        out.push_back(Value::tuple({e.first, e.second}));
                    return Value::list(std::move(out));
                });
            if (name == "update" || name == "subtract")
                return bind({}, [this, bump, name](std::vector<Value>& a) -> Value {
                    int64_t sign = (name == "update") ? 1 : -1;
                    if (a.size() > 1) {
                        if (a[1].k == VK::Counter)
                            for (auto& kv : *a[1].map)
                                bump(a[0], kv.first, sign * kv.second.i);
                        else if (a[1].k == VK::Dict)
                            for (auto& kv : *a[1].map)
                                bump(a[0], kv.first,
                                     sign * (kv.second.k == VK::Int
                                                 ? kv.second.i : 1));
                        else
                            iterateSeq(a[1], [&](Value& it, Env&) -> bool {
                                bump(a[0], it, sign); return true;
                            }, globals_);
                    }
                    return Value::none();
                });
            if (name == "copy")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    Value c = Value::counter();
                    *c.map = *a[0].map;
                    return c;
                });
            if (name == "clear")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    a[0].map->clear(); return Value::none();
                });
            break;
        }

        case VK::Bytes:
        case VK::ByteArray:
        case VK::View: {
            if (name == "hex")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    static const char* hx = "0123456789abcdef";
                    std::string s = bytesData(a[0]), o;
                    for (unsigned char c : s) {
                        o += hx[c >> 4];
                        o += hx[c & 0xf];
                    }
                    return Value::str(o);
                });
            if (name == "decode")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::str(bytesData(a[0]));
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)bytesData(a[0]).size());
                });
            if (name == "to_string")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::str(bytesData(a[0]));
                });
            if (name == "to_list" || name == "tolist")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> xs;
                    for (unsigned char c : bytesData(a[0]))
                        xs.push_back(Value::integer((int64_t)c));
                    return Value::list(std::move(xs));
                });
            if (name == "to_bytes")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    Value v = Value::str(bytesData(a[0]));
                    v.k = VK::Bytes;
                    return v;
                });
            if (name == "contains")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    int64_t needle = a.size() > 1 ? a[1].i : -1;
                    for (unsigned char c : bytesData(a[0]))
                        if ((int64_t)c == needle) return Value::boolean(true);
                    return Value::boolean(false);
                });
            if (name == "count")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    int64_t needle = a.size() > 1 ? a[1].i : -1;
                    int64_t n = 0;
                    for (unsigned char c : bytesData(a[0]))
                        if ((int64_t)c == needle) ++n;
                    return Value::integer(n);
                });
            if (name == "startswith" || name == "endswith")
                return bind({"sub"}, [name](std::vector<Value>& a) -> Value {
                    std::string x = bytesData(a[0]), y = bytesData(a[1]);
                    bool ok = name == "startswith"
                                  ? x.size() >= y.size() && x.compare(0, y.size(), y) == 0
                                  : x.size() >= y.size() && x.compare(x.size() - y.size(), y.size(), y) == 0;
                    return Value::boolean(ok);
                });
            if (name == "find" || name == "index")
                return bind({"sub"}, [name](std::vector<Value>& a) -> Value {
                    size_t p = bytesData(a[0]).find(bytesData(a[1]));
                    if (p == std::string::npos) {
                        if (name == "index") panicHere("bytes.index: subsequence not found");
                        return Value::integer(-1);
                    }
                    return Value::integer(static_cast<int64_t>(p));
                });
            if (name == "split")
                return bind({"sep"}, [](std::vector<Value>& a) -> Value {
                    std::string x = bytesData(a[0]), sep = bytesData(a[1]);
                    if (sep.empty()) panicHere("bytes.split: empty separator");
                    std::vector<Value> out;
                    size_t start = 0, p;
                    while ((p = x.find(sep, start)) != std::string::npos) {
                        Value part = Value::str(x.substr(start, p - start)); part.k = VK::Bytes;
                        out.push_back(std::move(part)); start = p + sep.size();
                    }
                    Value part = Value::str(x.substr(start)); part.k = VK::Bytes;
                    out.push_back(std::move(part)); return Value::list(std::move(out));
                });
            if (name == "join")
                return bind({"parts"}, [](std::vector<Value>& a) -> Value {
                    if (a[1].k != VK::List) panicHere("bytes.join: expected a list");
                    std::string out, sep = bytesData(a[0]);
                    for (size_t i = 0; i < a[1].vec->size(); ++i) {
                        if (i) out += sep;
                        out += bytesData((*a[1].vec)[i]);
                    }
                    Value v = Value::str(std::move(out)); v.k = VK::Bytes; return v;
                });
            if (name == "reverse")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string out = bytesData(a[0]); std::reverse(out.begin(), out.end());
                    if (a[0].k == VK::ByteArray) return Value::byteArray(std::move(out));
                    Value v = Value::str(std::move(out)); v.k = VK::Bytes; return v;
                });
            // mutating methods: only reachable through bytearray receivers
            if (name == "append" || name == "push_back")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].k != VK::ByteArray || !a[0].bstr)
                        panicHere("append(): expected a bytearray");
                    a[0].bstr->push_back((char)(a[1].i & 0xff));
                    return Value::none();
                });
            if (name == "extend" || name == "extend_from")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].k != VK::ByteArray || !a[0].bstr)
                        panicHere("extend(): expected a bytearray");
                    if (a.size() > 1 && isBuffer(a[1]))
                        a[0].bstr->append(bytesData(a[1]));
                    return Value::none();
                });
            if (name == "clear")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].k != VK::ByteArray || !a[0].bstr)
                        panicHere("clear(): expected a bytearray");
                    a[0].bstr->clear();
                    return Value::none();
                });
            if (name == "pop" || name == "pop_back")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].k != VK::ByteArray || !a[0].bstr)
                        panicHere("pop(): expected a bytearray");
                    if (a[0].bstr->empty()) panicHere("pop() on empty bytearray");
                    unsigned char c = (unsigned char)a[0].bstr->back();
                    a[0].bstr->pop_back();
                    return Value::integer((int64_t)c);
                });
            if (name == "insert")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].k != VK::ByteArray || !a[0].bstr) panicHere("insert(): expected a bytearray");
                    size_t p = std::min<size_t>(std::max<int64_t>(0, a[1].i), a[0].bstr->size());
                    a[0].bstr->insert(a[0].bstr->begin() + p, static_cast<char>(a[2].i & 0xff));
                    return Value::none();
                });
            if (name == "remove")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a[0].k != VK::ByteArray || !a[0].bstr) panicHere("remove(): expected a bytearray");
                    auto p = a[0].bstr->find(static_cast<char>(a[1].i & 0xff));
                    if (p == std::string::npos) panicHere("remove(): byte not found");
                    a[0].bstr->erase(p, 1); return Value::none();
                });
            break;
        }

        case VK::Str: {
            if (name == "intern")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return internSymbol(a[0].s);
                });
            if (name == "encode")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    if (a.size() > 1 && a[1].k == VK::Str && a[1].s != "utf-8" && a[1].s != "utf8")
                        panicHere("str.encode: only utf-8 is supported");
                    Value v = Value::str(a[0].s); v.k = VK::Bytes; return v;
                });
            if (name == "upper")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    for (char& c : s) c = (char)toupper((unsigned char)c);
                    return Value::str(s);
                });
            if (name == "lower" || name == "to_lower")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    for (char& c : s) c = (char)tolower((unsigned char)c);
                    return Value::str(s);
                });
            if (name == "to_upper")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    for (char& c : s) c = (char)toupper((unsigned char)c);
                    return Value::str(s);
                });
            if (name == "to_int")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    try {
                        size_t pos = 0;
                        const std::string& s = a[0].s;
                        long long v = std::stoll(s, &pos);
                        while (pos < s.size() &&
                               isspace((unsigned char)s[pos]))
                            ++pos;
                        if (pos != s.size()) return Value::none();
                        return Value::integer(v);
                    } catch (...) {
                        return Value::none();
                    }
                });
            if (name == "c_ptr")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    Value p;
                    p.k = VK::Ptr;
                    p.s = a[0].s;
                    return p;
                });
            if (name == "trim" || name == "strip")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    while (!s.empty() && isspace((unsigned char)s.front()))
                        s.erase(s.begin());
                    while (!s.empty() && isspace((unsigned char)s.back()))
                        s.pop_back();
                    return Value::str(s);
                });
            if (name == "split")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string sep = a.size() > 1 ? toStr(a[1]) : " ";
                    std::vector<Value> parts;
                    std::string s = a[0].s;
                    if (sep.empty()) {
                        for (char c : s)
                            parts.push_back(Value::str(std::string(1, c)));
                        return Value::list(std::move(parts));
                    }
                    size_t start = 0;
                    for (;;) {
                        size_t hit = s.find(sep, start);
                        parts.push_back(Value::str(
                            s.substr(start, hit == std::string::npos
                                                ? std::string::npos
                                                : hit - start)));
                        if (hit == std::string::npos) break;
                        start = hit + sep.size();
                    }
                    return Value::list(std::move(parts));
                });
            if (name == "split_lines")
                // Keep line splitting byte-preserving while recognizing all common EOL forms.
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> parts;
                    const std::string& s = a[0].s;
                    size_t start = 0;
                    for (size_t i = 0; i < s.size();) {
                        bool escaped = s[i] == '\\' && i + 1 < s.size() &&
                                       (s[i + 1] == 'n' || s[i + 1] == 'r');
                        if (s[i] != '\n' && s[i] != '\r' && !escaped) { ++i; continue; }
                        parts.push_back(Value::str(s.substr(start, i - start)));
                        if ((s[i] == '\r' || (escaped && s[i + 1] == 'r')) &&
                            i + 1 < s.size() && ((s[i + 1] == '\n') ||
                                                  (escaped && i + 3 < s.size() && s[i + 2] == '\\' && s[i + 3] == 'n'))) {
                            i += escaped ? 4 : 2;
                        } else {
                            i += escaped ? 2 : 1;
                        }
                        start = i;
                    }
                    parts.push_back(Value::str(s.substr(start)));
                    return Value::list(std::move(parts));
                });
            if (name == "split_whitespace")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> parts;
                    std::string word;
                    for (char32_t cp : decodeUtf8Lossy(a[0].s)) {
                        if (kirn::unicode::isSpace(cp)) {
                            if (!word.empty()) {
                                parts.push_back(Value::str(std::move(word)));
                                word.clear();
                            }
                        } else {
                            word += toStr(Value::chr(cp));
                        }
                    }
                    if (!word.empty()) parts.push_back(Value::str(std::move(word)));
                    return Value::list(std::move(parts));
                });
            if (name == "remove_prefix" || name == "remove_suffix")
                return bind({"affix"}, [&name](std::vector<Value>& a) -> Value {
                    std::string affix = a.size() > 1 ? toStr(a[1]) : "";
                    if (name == "remove_prefix") {
                        if (a[0].s.rfind(affix, 0) == 0) return Value::str(a[0].s.substr(affix.size()));
                    } else if (affix.size() <= a[0].s.size() &&
                               a[0].s.compare(a[0].s.size() - affix.size(), affix.size(), affix) == 0) {
                        return Value::str(a[0].s.substr(0, a[0].s.size() - affix.size()));
                    }
                    return Value::str(a[0].s);
                });
            if (name == "partition")
                return bind({"separator"}, [](std::vector<Value>& a) -> Value {
                    std::string sep = a.size() > 1 ? toStr(a[1]) : "";
                    size_t hit = a[0].s.find(sep);
                    if (hit == std::string::npos)
                        return Value::tuple({Value::str(a[0].s), Value::str(""), Value::str("")});
                    return Value::tuple({Value::str(a[0].s.substr(0, hit)),
                                         Value::str(sep),
                                         Value::str(a[0].s.substr(hit + sep.size()))});
                });
            if (name == "starts_with" || name == "ends_with") {
                bool starts = name == "starts_with";
                return bind({}, [starts](std::vector<Value>& a) -> Value {
                    std::string pfx =
                        a.size() > 1 ? toStr(a[1]) : "";
                    bool r = starts
                                 ? a[0].s.rfind(pfx, 0) == 0
                                 : (pfx.size() <= a[0].s.size() &&
                                    a[0].s.compare(
                                        a[0].s.size() - pfx.size(),
                                        pfx.size(), pfx) == 0);
                    return Value::boolean(r);
                });
            }
            if (name == "contains")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string sub = a.size() > 1 ? toStr(a[1]) : "";
                    return Value::boolean(
                        a[0].s.find(sub) != std::string::npos);
                });
            if (name == "replace")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string from = a.size() > 1 ? toStr(a[1]) : "";
                    std::string to = a.size() > 2 ? toStr(a[2]) : "";
                    std::string s = a[0].s;
                    if (!from.empty())
                        for (size_t p = 0; (p = s.find(from, p)) !=
                                           std::string::npos;
                             p += to.size())
                            s.replace(p, from.size(), to);
                    return Value::str(s);
                });
            if (name == "chars")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> cs;
                    for (char32_t cp : decodeUtf8Lossy(a[0].s))
                        cs.push_back(Value::chr(cp));
                    return Value::list(std::move(cs));
                });
            if (name == "code_points")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::vector<Value> cps;
                    for (char32_t cp : decodeUtf8Lossy(a[0].s))
                        cps.push_back(Value::integer(static_cast<int64_t>(cp)));
                    return Value::list(std::move(cps));
                });
            if (name == "char_at")
                return bind({"index"}, [](std::vector<Value>& a) -> Value {
                    if (a.size() < 2 || a[1].k != VK::Int) return Value::none();
                    auto cps = decodeUtf8Lossy(a[0].s);
                    int64_t i = a[1].i;
                    if (i < 0) i += static_cast<int64_t>(cps.size());
                    if (i < 0 || static_cast<size_t>(i) >= cps.size())
                        return Value::none();
                    return Value::chr(cps[static_cast<size_t>(i)]);
                });
            if (name == "bytes")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    Value out = Value::str(a[0].s);
                    out.k = VK::Bytes;
                    return out;
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer((int64_t)a[0].s.size());
                });
            if (name == "repeat")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    int64_t n = a.size() > 1 ? a[1].i : 0;
                    if (n <= 0) return Value::str("");
                    std::string out;
                    out.reserve(a[0].s.size() * (size_t)n);
                    for (int64_t i = 0; i < n; ++i) out += a[0].s;
                    return Value::str(out);
                });
            if (name == "find")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string sub = a.size() > 1 ? toStr(a[1]) : "";
                    size_t hit = a[0].s.find(sub);
                    return Value::integer(hit == std::string::npos
                                              ? -1
                                              : (int64_t)hit);
                });
            if (name == "rfind")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string sub = a.size() > 1 ? toStr(a[1]) : "";
                    size_t hit = a[0].s.rfind(sub);
                    return Value::integer(hit == std::string::npos ? -1 : (int64_t)hit);
                });
            if (name == "count")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string sub = a.size() > 1 ? toStr(a[1]) : "";
                    if (sub.empty()) return Value::integer(0);
                    int64_t n = 0;
                    for (size_t p = 0; (p = a[0].s.find(sub, p)) != std::string::npos; p += sub.size()) ++n;
                    return Value::integer(n);
                });
            if (name == "is_ascii" || name == "is_alpha" || name == "is_digit" ||
                name == "is_alnum" || name == "is_space" || name == "is_upper" ||
                name == "is_lower")
                return bind({}, [&name](std::vector<Value>& a) -> Value {
                    if (name == "is_ascii") {
                        for (unsigned char c : a[0].s) if (c >= 0x80) return Value::boolean(false);
                        return Value::boolean(true);
                    }
                    auto cps = decodeUtf8Lossy(a[0].s);
                    if (cps.empty()) return Value::boolean(false);
                    bool hasCased = false;
                    for (char32_t cp : cps) {
                        bool ok = name == "is_alpha" ? kirn::unicode::isAlpha(cp) :
                                  name == "is_digit" ? kirn::unicode::isDigit(cp) :
                                  name == "is_alnum" ? (kirn::unicode::isAlpha(cp) || kirn::unicode::isDigit(cp)) :
                                  name == "is_space" ? kirn::unicode::isSpace(cp) :
                                  name == "is_upper" ? kirn::unicode::isUpper(cp) : kirn::unicode::isLower(cp);
                        if ((name == "is_upper" || name == "is_lower") &&
                            (kirn::unicode::isUpper(cp) || kirn::unicode::isLower(cp))) hasCased = true;
                        if (!ok) return Value::boolean(false);
                    }
                    return Value::boolean((name != "is_upper" && name != "is_lower") || hasCased);
                });
            if (name == "capitalize")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    if (!s.empty())
                        s[0] = (char)toupper((unsigned char)s[0]);
                    return Value::str(s);
                });
            if (name == "trim_start" || name == "trim_end")
                return bind({}, [name](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    if (name == "trim_start")
                        while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
                    else
                        while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
                    return Value::str(std::move(s));
                });
            if (name == "swapcase" || name == "casefold" || name == "title")
                return bind({}, [name](std::vector<Value>& a) -> Value {
                    std::string s = a[0].s;
                    if (name == "title") {
                        bool start = true;
                        for (char& c : s) {
                            if (std::isspace((unsigned char)c)) { start = true; continue; }
                            c = (char)(start ? std::toupper((unsigned char)c) : std::tolower((unsigned char)c));
                            start = false;
                        }
                    } else {
                        for (char& c : s) {
                            if (name == "casefold") c = (char)std::tolower((unsigned char)c);
                            else if (std::islower((unsigned char)c)) c = (char)std::toupper((unsigned char)c);
                            else if (std::isupper((unsigned char)c)) c = (char)std::tolower((unsigned char)c);
                        }
                    }
                    return Value::str(std::move(s));
                });
            if (name == "ljust" || name == "rjust" || name == "center")
                return bind({"width", "fill"}, [name](std::vector<Value>& a) -> Value {
                    int64_t width = a.size() > 1 ? a[1].i : (int64_t)a[0].s.size();
                    std::string fill = a.size() > 2 ? toStr(a[2]) : " ";
                    if (fill.empty() || fill.size() != 1) panicHere("string padding requires one fill character");
                    if (width <= (int64_t)a[0].s.size()) return a[0];
                    size_t n = (size_t)(width - a[0].s.size());
                    if (name == "ljust") return Value::str(a[0].s + std::string(n, fill[0]));
                    if (name == "rjust") return Value::str(std::string(n, fill[0]) + a[0].s);
                    size_t left = n / 2, right = n - left;
                    return Value::str(std::string(left, fill[0]) + a[0].s + std::string(right, fill[0]));
                });
            if (name == "zfill")
                return bind({"width"}, [](std::vector<Value>& a) -> Value {
                    int64_t width = a.size() > 1 ? a[1].i : (int64_t)a[0].s.size();
                    if (width <= (int64_t)a[0].s.size()) return a[0];
                    size_t n = (size_t)(width - a[0].s.size());
                    if (!a[0].s.empty() && (a[0].s[0] == '+' || a[0].s[0] == '-'))
                        return Value::str(a[0].s.substr(0, 1) + std::string(n, '0') + a[0].s.substr(1));
                    return Value::str(std::string(n, '0') + a[0].s);
                });
            break;
        }

        case VK::Symbol: {
            if (name == "intern")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return a[0];
                });
            if (name == "identity")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer(static_cast<int64_t>(a[0].symbolId));
                });
            if (name == "to_str" || name == "to_string")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::str(a[0].s);
                });
            if (name == "len")
                return bind({}, [](std::vector<Value>& a) -> Value {
                    return Value::integer(static_cast<int64_t>(a[0].s.size()));
                });
            break;
        }

        case VK::Int: {
            // A Phase-1 integral method takes its semantics from the declared
            // width a: e.g. `var a: i32 = ...` bounds `checked_*` to i32.
            // Bare `int`/`isize` use the full i64 (unsigned usize => u64).
            int wb = 64;  bool wu = false;
            const std::string& wn = obj.declTyName;
            if (!intNameBits(wn, wb, wu)) { wb = 64; wu = false; }
            if (wb < 1 || wb > 64) wb = 64;
            const uint64_t wmask = wb >= 64 ? ~0ull : (1ull << wb) - 1ull;

            // {{{ checked semantics (Option == Value::none() on overflow) }}}
            if (name == "checked_add" || name == "checked_sub" ||
                name == "checked_mul" || name == "checked_div" ||
                name == "checked_rem") {
                return bind({"rhs"}, [wb, wu, wmask, &name](std::vector<Value>& a) -> Value {
                    int64_t rl = a[0].i, rr = a[1].i;
                    if (!wu) {
                        i128 smin = wb >= 64 ? (i128)LLONG_MIN
                                                 : (i128)(-(1ll << (wb - 1)));
                        i128 smax = wb >= 64 ? (i128)LLONG_MAX
                                                 : (i128)((1ll << (wb - 1)) - 1);
                        i128 wide = 0;
                        bool division = name == "checked_div" || name == "checked_rem";
                        if (division) {
                            if (rr == 0) return Value::none();
                            if (rl == (wb >= 64 ? LLONG_MIN : -(int64_t)(1ll << (wb - 1))) && rr == -1)
                                return Value::none();
                            wide = name == "checked_div" ? (i128)(rl / rr)
                                                              : (i128)(rl % rr);
                        } else {
                            wide = name == "checked_add" ? (i128)(rl) + (i128)rr
                                 : name == "checked_sub" ? (i128)(rl) - (i128)rr
                                                         : (i128)(rl) * (i128)rr;
                        }
                        if (wide >= smin && wide <= smax) return Value::integer((int64_t)wide);
                        return Value::none();
                    }
                    u128 u0 = (u128)((uint64_t)rl & wmask),
                                      u1 = (u128)((uint64_t)rr & wmask);
                    u128 umax = wb >= 64 ? (u128)ULLONG_MAX
                                                     : (u128)((1ull << wb) - 1ull);
                    u128 r;
                    if (name == "checked_add") r = u0 + u1;
                    else if (name == "checked_sub") r = u0 >= u1 ? u0 - u1 : (u128)~0ull;
                    else if (name == "checked_mul") r = u0 * u1;
                    else {
                        if (u1 == 0) return Value::none();
                        r = name == "checked_div" ? u0 / u1 : u0 % u1;
                    }
                    return r <= umax ? Value::integer((int64_t)r) : Value::none();
                });
            }
            if (name == "checked_neg") {
                return bind({}, [wb, wu](std::vector<Value>& a) -> Value {
                    if (wu) return Value::none();
                    int64_t v = a[0].i;
                    if (wb < 64 && v == -((int64_t)(1ll << (wb - 1)))) return Value::none();
                    return Value::integer(-v);
                });
            }
            if (name == "checked_shl" || name == "checked_shr") {
                return bind({"rhs"}, [wb, wu, &name](std::vector<Value>& a) -> Value {
                    int64_t rl = a[0].i, rr = a[1].i;
                    if (rr < 0 || rr >= wb) return Value::none();
                    if (name == "checked_shr")
                        return Value::integer(rl >> rr);
                    i128 wide = (i128)rl << rr;
                    i128 smin = wu ? 0
                                       : wb >= 64 ? LLONG_MIN
                                                  : (i128)(-(1ll << (wb - 1)));
                    i128 smax = wu ? (wb >= 64 ? (i128)ULLONG_MAX
                                                   : (i128)((1ull << wb) - 1ull))
                                       : wb >= 64 ? LLONG_MAX
                                                  : (i128)((1ll << (wb - 1)) - 1);
                    return (wide >= smin && wide <= smax)
                               ? Value::integer((int64_t)wide)
                               : Value::none();
                });
            }
            if (name == "checked_pow") {
                return bind({"rhs"}, [wb, wu, &name](std::vector<Value>& a) -> Value {
                    int64_t base = a[0].i, exp = a[1].i;
                    if (exp < 0) return Value::none();
                    i128 wide = 1;
                    for (int64_t i = 0; i < exp && i < 256; ++i)
                        wide *= (i128)base;
                    i128 smin = wu ? 0
                                       : wb >= 64 ? LLONG_MIN
                                                  : (i128)(-(1ll << (wb - 1)));
                    i128 smax = wu ? (wb >= 64 ? (i128)ULLONG_MAX
                                                   : (i128)((1ull << wb) - 1ull))
                                       : wb >= 64 ? LLONG_MAX
                                                  : (i128)((1ll << (wb - 1)) - 1);
                    return (wide >= smin && wide <= smax)
                               ? Value::integer((int64_t)wide)
                               : Value::none();
                });
            }

            // {{{ wrapping_* }}}
            if (name.rfind("wrapping_", 0) == 0) {
                return bind({"rhs"}, [wb, wu, wmask, &name](std::vector<Value>& a) -> Value {
                    int64_t rl = a[0].i, rr = a[1].i;
                    if (wu) {
                        uint64_t r = 0;
                        if (name == "wrapping_add") r = (uint64_t)rl + (uint64_t)rr;
                        else if (name == "wrapping_sub") r = (uint64_t)rl - (uint64_t)rr;
                        else if (name == "wrapping_mul") r = (uint64_t)rl * (uint64_t)rr;
                        else if (name == "wrapping_div") { if (rr == 0) panicHere("division by zero"); r = (uint64_t)rl / (uint64_t)rr; }
                        else if (name == "wrapping_rem") { if (rr == 0) panicHere("division by zero"); r = (uint64_t)rl % (uint64_t)rr; }
                        else if (name == "wrapping_shl")
                            r = (uint64_t)rl << (uint64_t)(rr & (wb - 1));
                        else if (name == "wrapping_shr")
                            r = (uint64_t)rl >> (uint64_t)(rr & (wb - 1));
                        else if (name == "wrapping_pow") {
                            r = 1;
                            uint64_t b = (uint64_t)rl;
                            int64_t e = rr;
                            for (int64_t i = 0; i < e; ++i) r *= b;
                        }
                        else { panicHere("no such wrapping op '" + name + "'"); }
                        r &= wmask;
                        return Value::integer((int64_t)r);
                    }
                    int64_t r = 0;
                    if (name == "wrapping_add") r = (int64_t)((uint64_t)rl + (uint64_t)rr);
                    else if (name == "wrapping_sub") r = (int64_t)((uint64_t)rl - (uint64_t)rr);
                    else if (name == "wrapping_mul") r = (int64_t)((uint64_t)rl * (uint64_t)rr);
                    else if (name == "wrapping_div") { if (rr == 0) panicHere("division by zero"); r = rl / rr; }
                    else if (name == "wrapping_rem") { if (rr == 0) panicHere("division by zero"); r = rl % rr; }
                    else if (name == "wrapping_neg") r = -rl;
                    else if (name == "wrapping_abs") r = rl < 0 ? (rl == LLONG_MIN ? LLONG_MIN : -rl) : rl;
                    else if (name == "wrapping_shl")
                        r = (int64_t)((uint64_t)rl << (uint64_t)(rr & (wb - 1)));
                    else if (name == "wrapping_shr")
                        r = (int64_t)((uint64_t)rl >> (uint64_t)(rr & (wb - 1)));
                    else if (name == "wrapping_pow") {
                        r = 1;
                        uint64_t b = (uint64_t)rl;
                        for (int64_t i = 0; i < rr; ++i) r = (int64_t)((uint64_t)r * b);
                    }
                    else { panicHere("no such wrapping op"); }
                    if (wb >= 64) return Value::integer(r);
                    r = (int64_t)((uint64_t)r & wmask);
                    if (!wu && (r & (1ll << (wb - 1))))
                        r = (int64_t)((int64_t)r | (int64_t)(~wmask));
                    return Value::integer(r);
                });
            }

            // {{{ saturating_* }}}
            if (name.rfind("saturating_", 0) == 0) {
                return bind({"rhs"}, [wb, wu, wmask, &name](std::vector<Value>& a) -> Value {
                    int64_t rl = a[0].i, rr = a[1].i;
                    i128 smin = wu ? 0 : wb >= 64 ? LLONG_MIN : (i128)(-(1ll << (wb - 1)));
                    i128 smax = wu
                                        ? (wb >= 64 ? LLONG_MAX : (i128)((1ull << wb) - 1ull))
                                        : (wb >= 64 ? LLONG_MAX : (i128)((1ll << (wb - 1)) - 1));
                    i128 wide = 0;
                    if (name == "saturating_add") wide = (i128)rl + (i128)rr;
                    else if (name == "saturating_sub") wide = (i128)rl - (i128)rr;
                    else if (name == "saturating_mul") wide = (i128)rl * (i128)rr;
                    else if (name == "saturating_neg") wide = -(i128)rl;
                    else if (name == "saturating_abs") wide = rl < 0 ? -(i128)rl : rl;
                    else if (name == "saturating_div") { if (rr == 0) return Value::none(); wide = (i128)rl / rr; }
                    else if (name == "saturating_pow") {
                        if (rr < 0) return Value::none();
                        wide = 1;
                        for (int64_t i = 0; i < rr && i < 256; ++i)
                            wide *= (i128)rl;
                    }
                    else { panicHere("no such saturating op"); }
                    if (wide < smin) return Value::integer((int64_t)smin);
                    if (wide > smax) return Value::integer((int64_t)smax);
                    return Value::integer((int64_t)wide);
                });
            }

            // {{{ euclid & ceil }}}
            if (name == "div_euclid" || name == "rem_euclid" || name == "div_ceil") {
                return bind({"rhs"}, [wu, &name](std::vector<Value>& a) -> Value {
                    int64_t x = a[0].i, y = a[1].i;
                    if (y == 0) panicHere("division by zero");
                    if (wu) {
                        int64_t a0 = x < 0 ? 0 : x, b0 = y <= 0 ? 1 : y;
                        if (name == "div_ceil") return Value::integer((a0 + b0 - 1) / b0);
                        int64_t q = a0 / b0;
                        return name == "div_euclid" ? Value::integer(q)
                                                    : Value::integer(a0 - q * b0);
                    }
                    if (name == "div_ceil") {
                        int64_t q = x / y, r = x - q * y;
                        if (r != 0 && ((x > 0) == (y > 0))) q += 1;
                        return Value::integer(q);
                    }
                    // Rust euclidean division: quotient rounded toward -inf on
                    // negative remainder, remainder always in [0, |y|) for
                    // div_euclid; rem_euclid remainder never negative.
                    int64_t q = x / y;
                    int64_t r = x % y;
                    if (r < 0) {
                        if (name == "rem_euclid") {
                            return Value::integer(y < 0 ? r - y : r + y);
                        }
                        return Value::integer(y > 0 ? q - 1 : q + 1);
                    }
                    return Value::integer(name == "rem_euclid" ? r : q);
                });
            }

            // {{{ bit window: counts from the masked representation (Rust parity) }}}
            if (name == "count_ones" || name == "count_zeros" ||
                name == "leading_zeros" || name == "trailing_zeros" ||
                name == "leading_ones" || name == "trailing_ones" ||
                name == "is_power_of_two" || name == "next_power_of_two" ||
                name == "abs" || name == "signum" || name == "ilog2" ||
                name == "min" || name == "max" || name == "bits" ||
                name == "reverse_bits" || name == "swap_bytes" ||
                name == "pow" || name == "pow_glam") {
                return bind({}, [wb, wu, wmask, &name](std::vector<Value>& a) -> Value {
                    int64_t v = a[0].i;
                    uint64_t u = wu ? ((uint64_t)v & wmask)
                                    : (wb >= 64 ? (uint64_t)v : (uint64_t)v & wmask);
                    auto maskBits = [&](void) -> int { return wb; };
                    (void)maskBits;
                    if (name == "count_ones") {
                        int n = 0; unsigned long long x = (unsigned long long)u;
                        while (x) { n += (int)(x & 1ull); x >>= 1; }
                        return Value::integer(n);
                    }
                    if (name == "count_zeros") {
                        int ones = 0; unsigned long long x = (unsigned long long)u;
                        while (x) { ones += (int)(x & 1ull); x >>= 1; }
                        return Value::integer(wb - ones);
                    }
                    if (name == "leading_zeros" || name == "leading_ones") {
                        unsigned long long x = (unsigned long long)u;
                        if (name == "leading_ones") x = ~x & wmask;
                        int leading = 0;
                        if (x == 0) return Value::integer(wb);
                        // count from the MSB of the field:
                        for (int i = wb - 1; i >= 0; --i) {
                            if (x & (1ull << i)) break;
                            leading++;
                        }
                        return Value::integer(leading);
                    }
                    if (name == "trailing_zeros" || name == "trailing_ones") {
                        unsigned long long x = (unsigned long long)u;
                        if (name == "trailing_ones") x = ~x & wmask;
                        if (x == 0) return Value::integer(wb);
                        int t = 0;
                        while (t < wb && !(x & (1ull << t))) t++;
                        return Value::integer(t);
                    }
                    if (name == "is_power_of_two") {
                        if (wu) return Value::boolean(u != 0 && (u & (u - 1)) == 0);
                        return Value::boolean(v > 0 && (v & (v - 1)) == 0);
                    }
                    if (name == "next_power_of_two") {
                        unsigned long long x = wu ? (unsigned long long)u : (v <= 0 ? 0ULL : (unsigned long long)v);
                        if (x == 0) return Value::integer(1);
                        x--;
                        x |= x >> 1; x |= x >> 2; x |= x >> 4; x |= x >> 8; x |= x >> 16; x |= x >> 32;
                        return Value::integer((int64_t)(x + 1));
                    }
                    if (name == "abs") {
                        if (wu) return Value::integer(wu && wb < 64 && (uint64_t)v > 0 && wb < 64 ? (int64_t)((uint64_t)v & wmask) : (int64_t)v);
                        if (v == LLONG_MIN) return Value::none();
                        return Value::integer(v < 0 ? -v : v);
                    }
                    if (name == "signum") return Value::integer(v == 0 ? 0 : (v > 0 ? 1 : -1));
                    if (name == "ilog2") {
                        if (wu) u = v < 0 ? (uint64_t)v & wmask : (uint64_t)v;
                        long long x = v <= 0 ? (long long)((uint64_t)v) : (long long)v;
                        if (x <= 0) return Value::none();
                        int n = 0; while ((1LL << (n + 1)) <= x) n++;
                        return Value::integer(n);
                    }
                    if (name == "bits") return Value::integer(wb);
                    if (name == "min") {
                        if (wu) return Value::integer(0);
                        if (wb >= 64) return Value::integer(LLONG_MIN);
                        return Value::integer(-(int64_t)(1ll << (wb - 1)));
                    }
                    if (name == "max") {
                        if (wu) return Value::integer((int64_t)wmask);
                        if (wb >= 64) return Value::integer(LLONG_MAX);
                        return Value::integer((int64_t)((1ll << (wb - 1)) - 1));
                    }
                    if (name == "reverse_bits") {
                        uint64_t r = 0;
                        for (int i = 0; i < wb; ++i)
                            if (u & (1ull << i)) r |= (1ull << (wb - 1 - i));
                        if (!wu && wb < 64 && (r & (1ull << (wb - 1))))
                            r |= ~wmask;
                        return Value::integer((int64_t)r);
                    }
                    if (name == "swap_bytes") {
                        uint64_t r = u;
                        if (wb == 16) r = ((u & 0xffull) << 8) | ((u >> 8) & 0xffull);
                        else if (wb == 32)
                            r = ((u & 0xffull) << 24) | ((u & 0xff00ull) << 8) |
                                ((u >> 8) & 0xff00ull) | ((u >> 24) & 0xffull);
                        else if (wb == 64)
                            r = kirn::bswap64(u);
                        if (!wu && wb < 64 && (r & (1ull << (wb - 1))))
                            r |= ~wmask;
                        return Value::integer((int64_t)r);
                    }
                    // noop fallback via pow: user can add
                    panicHere("internal method not available");
                    return Value::none();
                });
            }
            // {{{ rotates: masked count within the declared width }}}
            if (name == "rotate_left" || name == "rotate_right") {
                return bind({"rhs"}, [wb, wu, wmask, &name](std::vector<Value>& a) -> Value {
                    uint64_t u = a[0].i < 0 && !wu ? ((uint64_t)a[0].i & wmask)
                                                   : ((uint64_t)a[0].i & wmask);
                    int64_t n = a[1].i % wb;
                    if (n < 0) n += wb;
                    uint64_t r;
                    if (wb == 64) {
                        r = name == "rotate_left" ? ((u << n) | (u >> ((64 - n) % 64)))
                                                  : ((u >> n) | (u << ((64 - n) % 64)));
                    } else {
                        uint64_t mask = wmask;
                        r = name == "rotate_left"
                                ? (((u << n) | (u >> ((wb - n) % wb))) & mask)
                                : (((u >> n) | (u << ((wb - n) % wb))) & mask);
                    }
                    if (!wu && wb < 64 && (r & (1ull << (wb - 1)))) r |= ~wmask;
                    return Value::integer((int64_t)r);
                });
            }
            if (name == "pow") {
                return bind({"exp"}, [wb, wu, wmask, &name](std::vector<Value>& a) -> Value {
                    int64_t base = a[0].i, exp = a[1].i;
                    if (exp < 0) return Value::none();
                    i128 r = 1, b = base;
                    for (int64_t i = 0; i < exp; ++i) {
                        r *= (i128)b;
                        u128 lim = wmask;
                        if (wu) { r &= (i128)wmask; }
                        else { // signed saturate-ish overflow as saturating? use wrapping to keep total sound applying mask:
                            r &= (i128)wmask; }
                        (void)lim;
                    }
                    int64_t v = (int64_t)r;
                    if (!wu && wb < 64 && (v & (1ll << (wb - 1))))
                        v = (int64_t)((int64_t)r | (int64_t)(~wmask));
                    return Value::integer(v);
                });
            }
            break;
        }

        case VK::BigInt: {
            if (name == "pow") {
                return bind({"exp"}, [bigOf, bigVal](std::vector<Value>& a) -> Value {
                    bignum::Big base = bigOf(a[0]);
                    bignum::Big exp  = bigOf(a[1]);
                    if (exp.neg || exp.limbs.size() > 1) return Value::none();
                    uint64_t e = exp.limbs.empty() ? 0 : exp.limbs[0];
                    return bigVal(base.pow(e));
                });
            }
            if (name == "powmod") {
                return bind({"exp", "mod"}, [bigOf, bigVal](std::vector<Value>& a) -> Value {
                    bignum::Big base = bigOf(a[0]);
                    bignum::Big exp  = bigOf(a[1]);
                    bignum::Big mod  = bigOf(a[2]);
                    if (mod.zero()) return Value::none();
                    return bigVal(base.powmod(exp, mod));
                });
            }
            if (name == "bit_length") {
                return bind({}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    return Value::integer(bignum::bitLength(b.limbs));
                });
            }
            if (name == "bit_count") {
                return bind({}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    return Value::integer(bignum::bitCount(b.limbs));
                });
            }
            if (name == "to_int") {
                return bind({}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    if (b.limbs.empty()) return Value::integer(0);
                    uint64_t lo = b.limbs[0];
                    int64_t v = (int64_t)lo;
                    if (b.neg) v = -(int64_t)lo;
                    return Value::integer(v);
                });
            }
            if (name == "is_prime") {
                return bind({}, [bigOf](std::vector<Value>& a) -> Value {
                    return Value::boolean(bignum::isPrime(bigOf(a[0])));
                });
            }
            if (name == "gcd" || name == "lcm") {
                bool isLcm = name == "lcm";
                return bind({"other"}, [bigOf, bigVal, isLcm](std::vector<Value>& a) -> Value {
                    bignum::Big x = bigOf(a[0]), y = bigOf(a[1]);
                    bignum::Big g = bignum::gcd(x, y);
                    if (!isLcm) return bigVal(g);
                    if (g.zero()) return bigVal(g);
                    bignum::Big l = x.div(g).mul(y).abs();
                    return bigVal(l);
                });
            }
            if (name == "mod_inverse") {
                return bind({"mod"}, [bigOf, bigVal](std::vector<Value>& a) -> Value {
                    bignum::Big inv;
                    if (!bignum::modInverse(bigOf(a[0]), bigOf(a[1]), inv))
                        return Value::none();
                    return bigVal(inv);
                });
            }
            if (name == "mod_sqrt") {
                return bind({"mod"}, [bigOf, bigVal](std::vector<Value>& a) -> Value {
                    bignum::Big r;
                    if (!bignum::modSqrt(bigOf(a[0]), bigOf(a[1]), r))
                        return Value::none();
                    return bigVal(r);
                });
            }
            if (name == "to_rational") {
                return bind({}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    if (b.limbs.empty()) {
                        Value v; v.k = VK::Rational; v.num = 0; v.den = 1;
                        return v;
                    }
                    for (size_t i = 1; i < b.limbs.size(); ++i)
                        if (b.limbs[i] != 0)
                            panicHere("rational numerator out of range");
                    if (b.limbs[0] > (uint64_t)INT64_MAX) {
                        panicHere("rational numerator out of range");
                    }
                    Value v; v.k = VK::Rational;
                    v.num = (int64_t)b.limbs[0];
                    v.den = 1;
                    if (b.neg) v.num = -v.num;
                    return v;
                });
            }
            if (name == "to_string") {
                return bind({"base"}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    if (a.size() > 1 && a[1].k == VK::Int)
                        return Value::str(b.toStringBase((unsigned)a[1].i));
                    return Value::str(b.toString());
                });
            }
            if (name == "to_float") {
                return bind({}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    return Value::floating(std::stod(b.toString()));
                });
            }
            if (name == "to_bytes") {
                return bind({"len", "endian"}, [bigOf](std::vector<Value>& a) -> Value {
                    bignum::Big b = bigOf(a[0]);
                    int64_t n = (a.size() > 1 && a[1].k == VK::Int)
                                    ? a[1].i
                                    : (int64_t)((bignum::bitLength(b.limbs) + 7) / 8);
                    if (n < 0) panicHere("to_bytes: length must be non-negative");
                    std::vector<uint8_t> bytes((size_t)n, 0);
                    std::vector<uint8_t> mag;
                    for (uint64_t l : b.limbs)
                        for (int i = 0; i < 8; ++i)
                            mag.push_back((uint8_t)((l >> (8 * i)) & 0xff));
                    for (int64_t i = 0; i < n && i < (int64_t)mag.size(); ++i)
                        bytes[i] = mag[i];
                    if (b.neg) {
                        int carry = 1;
                        for (int64_t i = 0; i < n; ++i) {
                            int xx = (uint8_t)~bytes[i] + carry;
                            bytes[i] = (uint8_t)xx;
                            carry = xx >> 8;
                        }
                    }
                    if (a.size() > 2 && a[2].k == VK::Str && a[2].s == "big")
                        std::reverse(bytes.begin(), bytes.end());
                    Value bv = Value::str(std::string(bytes.begin(), bytes.end()));
                    bv.k = VK::Bytes;
                    return bv;
                });
            }
            break;
        }

        case VK::Float: {
            double d = obj.d;
            auto fn1 = [&](double (*f)(double)) {
                return bind({}, [d, f](std::vector<Value>&) -> Value {
                    return Value::floating(f(d));
                });
            };
            if (name == "floor") return bind({}, [d](std::vector<Value>&) { return Value::integer((int64_t)std::floor(d)); });
            if (name == "ceil")  return bind({}, [d](std::vector<Value>&) { return Value::integer((int64_t)std::ceil(d)); });
            if (name == "trunc") return bind({}, [d](std::vector<Value>&) { return Value::integer((int64_t)std::trunc(d)); });
            if (name == "round") {
                return bind({"n"}, [d](std::vector<Value>& a) -> Value {
                    if (a.size() > 1 && a[1].k == VK::Int) {
                        double p = std::pow(10.0, (double)a[1].i);
                        return Value::floating(std::nearbyint(d * p) / p);
                    }
                    return Value::integer((int64_t)std::nearbyint(d));
                });
            }
            if (name == "fract") return bind({}, [d](std::vector<Value>&) { return Value::floating(d - std::trunc(d)); });
            if (name == "abs")   return bind({}, [d](std::vector<Value>&) { return Value::floating(std::fabs(d)); });
            if (name == "signum") return bind({}, [d](std::vector<Value>&) { return Value::floating(d > 0 ? 1.0 : d < 0 ? -1.0 : d); });
            if (name == "sqrt")  return fn1(&std::sqrt);
            if (name == "exp")   return fn1(&std::exp);
            if (name == "ln")    return fn1(&std::log);
            if (name == "log2")  return fn1(&std::log2);
            if (name == "log10") return fn1(&std::log10);
            if (name == "log") {
                return bind({"base"}, [d](std::vector<Value>& a) -> Value {
                    double b = a.size() > 1 ? (a[1].k == VK::Float ? a[1].d : (double)a[1].i) : std::exp(1.0);
                    return Value::floating(std::log(d) / std::log(b));
                });
            }
            if (name == "sin") return fn1(&std::sin);
            if (name == "cos") return fn1(&std::cos);
            if (name == "tan") return fn1(&std::tan);
            if (name == "asin") return fn1(&std::asin);
            if (name == "acos") return fn1(&std::acos);
            if (name == "atan") return fn1(&std::atan);
            if (name == "sinh") return fn1(&std::sinh);
            if (name == "cosh") return fn1(&std::cosh);
            if (name == "tanh") return fn1(&std::tanh);
            if (name == "atan2") {
                return bind({"x"}, [d](std::vector<Value>& a) -> Value {
                    double x = a.size() > 1 ? (a[1].k == VK::Float ? a[1].d : (double)a[1].i) : 0.0;
                    return Value::floating(std::atan2(d, x));
                });
            }
            if (name == "pow") {
                return bind({"exp"}, [d](std::vector<Value>& a) -> Value {
                    double e = a.size() > 1 ? (a[1].k == VK::Float ? a[1].d : (double)a[1].i) : 1.0;
                    return Value::floating(std::pow(d, e));
                });
            }
            if (name == "copysign") {
                return bind({"sign"}, [d](std::vector<Value>& a) -> Value {
                    double s = a.size() > 1 ? (a[1].k == VK::Float ? a[1].d : (double)a[1].i) : d;
                    return Value::floating(std::copysign(d, s));
                });
            }
            if (name == "is_nan")      return bind({}, [d](std::vector<Value>&) { return Value::boolean(std::isnan(d)); });
            if (name == "is_infinite") return bind({}, [d](std::vector<Value>&) { return Value::boolean(std::isinf(d)); });
            if (name == "is_finite")   return bind({}, [d](std::vector<Value>&) { return Value::boolean(std::isfinite(d)); });
            if (name == "to_degrees")  return bind({}, [d](std::vector<Value>&) { return Value::floating(d * 180.0 / 3.14159265358979323846); });
            if (name == "to_radians")  return bind({}, [d](std::vector<Value>&) { return Value::floating(d * 3.14159265358979323846 / 180.0); });
            if (name == "total_cmp") {
                return bind({"other"}, [d](std::vector<Value>& a) -> Value {
                    double o = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
                    uint64_t x = 0, y = 0;
                    std::memcpy(&x, &d, 8);
                    std::memcpy(&y, &o, 8);
                    auto key = [](uint64_t b) -> int64_t {
                        return (b & 0x8000000000000000ull)
                                   ? (int64_t)~b
                                   : (int64_t)(b ^ 0x8000000000000000ull);
                    };
                    int64_t kx = key(x), ky = key(y);
                    return Value::integer(kx < ky ? -1 : kx > ky ? 1 : 0);
                });
            }
            if (name == "min") {
                return bind({"other"}, [d](std::vector<Value>& a) -> Value {
                    double o = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
                    return Value::floating(std::fmin(d, o));
                });
            }
            if (name == "max") {
                return bind({"other"}, [d](std::vector<Value>& a) -> Value {
                    double o = a[1].k == VK::Float ? a[1].d : (double)a[1].i;
                    return Value::floating(std::fmax(d, o));
                });
            }
            break;
        }

        case VK::Rational: {
            if (name == "numerator")   return bind({}, [](std::vector<Value>& a) { return Value::integer(a[0].num); });
            if (name == "denominator") return bind({}, [](std::vector<Value>& a) { return Value::integer(a[0].den); });
            if (name == "to_float")    return bind({}, [](std::vector<Value>& a) { return Value::floating((double)a[0].num / (double)a[0].den); });
            if (name == "to_int") {
                return bind({}, [](std::vector<Value>& a) {
                    int64_t n = a[0].num, d = a[0].den;
                    return Value::integer((n >= 0 ? n : -n) / d * (n >= 0 ? 1 : -1));
                });
            }
            if (name == "abs") {
                return bind({}, [](std::vector<Value>& a) {
                    Value v = a[0];
                    if (v.num < 0) v.num = -v.num;
                    return v;
                });
            }
            break;
        }

        case VK::Complex: {
            if (name == "real") return Value::floating(obj.re);
            if (name == "imag") return Value::floating(obj.im);
            if (name == "conjugate" || name == "conj")
                return bind({}, [](std::vector<Value>& a) { return Value::complexNum(a[0].re, -a[0].im); });
            if (name == "abs")
                return bind({}, [](std::vector<Value>& a) { return Value::floating(std::hypot(a[0].re, a[0].im)); });
            if (name == "arg")
                return bind({}, [](std::vector<Value>& a) { return Value::floating(std::atan2(a[0].im, a[0].re)); });
            if (name == "exp")
                return bind({}, [](std::vector<Value>& a) { return fromCplx(std::exp(toCplx(a[0]))); });
            if (name == "log")
                return bind({}, [](std::vector<Value>& a) { return fromCplx(std::log(toCplx(a[0]))); });
            if (name == "sqrt")
                return bind({}, [](std::vector<Value>& a) { return fromCplx(std::sqrt(toCplx(a[0]))); });
            if (name == "sin")
                return bind({}, [](std::vector<Value>& a) { return fromCplx(std::sin(toCplx(a[0]))); });
            if (name == "cos")
                return bind({}, [](std::vector<Value>& a) { return fromCplx(std::cos(toCplx(a[0]))); });
            if (name == "tan")
                return bind({}, [](std::vector<Value>& a) { return fromCplx(std::tan(toCplx(a[0]))); });
            if (name == "pow") {
                return bind({"exp"}, [](std::vector<Value>& a) -> Value {
                    return fromCplx(std::pow(toCplx(a[0]), toCplx(a[1])));
                });
            }
            break;
        }

        case VK::Decimal: {
            if (name == "to_float")
                return bind({}, [](std::vector<Value>& a) { return Value::floating(decToDouble(a[0])); });
            if (name == "to_int")
                return bind({}, [](std::vector<Value>& a) { return Value::integer(decToI64Trunc(a[0])); });
            if (name == "abs") {
                return bind({}, [](std::vector<Value>& a) {
                    Value v = a[0];
                    v.dneg = false;
                    return v;
                });
            }
            if (name == "sqrt") {
                return bind({}, [](std::vector<Value>& a) {
                    if (a[0].dneg && a[0].mant != "0")
                        panicHere("decimal: sqrt of a negative value");
                    return decFromDouble(std::sqrt(decToDouble(a[0])));
                });
            }
            if (name == "ln" || name == "log")
                return bind({}, [](std::vector<Value>& a) { return decFromDouble(std::log(decToDouble(a[0]))); });
            if (name == "exp")
                return bind({}, [](std::vector<Value>& a) { return decFromDouble(std::exp(decToDouble(a[0]))); });
            if (name == "quantize") {
                return bind({"exp"}, [](std::vector<Value>& a) {
                    int64_t e = a.size() > 1
                                    ? (a[1].k == VK::Int ? a[1].i : (int64_t)a[1].d)
                                    : 0;
                    return decQuantize(a[0], e);
                });
            }
            if (name == "floor") return bind({}, [](std::vector<Value>& a) { return decFloorValue(a[0]); });
            if (name == "ceil")  return bind({}, [](std::vector<Value>& a) { return decCeilValue(a[0]); });
            if (name == "trunc") return bind({}, [](std::vector<Value>& a) { return decTruncValue(a[0]); });
            if (name == "round") return bind({}, [](std::vector<Value>& a) { return decQuantize(a[0], 0); });
            if (name == "is_zero") return bind({}, [](std::vector<Value>& a) { return Value::boolean(a[0].mant == "0"); });
            if (name == "is_signed") return bind({}, [](std::vector<Value>& a) { return Value::boolean(a[0].dneg && a[0].mant != "0"); });
            if (name == "is_nan") return bind({}, [](std::vector<Value>&) { return Value::boolean(false); });
            if (name == "compare") return bind({"other"}, [](std::vector<Value>& a) {
                if (a[1].k != VK::Decimal && a[1].k != VK::Int)
                    panicHere("decimal: compare requires Decimal or Int");
                Value b = a[1].k == VK::Decimal ? a[1] : decFromSigned(std::to_string(a[1].i), 0);
                int c = decCmp(a[0], b);
                return Value::integer(c < 0 ? -1 : c > 0 ? 1 : 0);
            });
            if (name == "min" || name == "max") return bind({"other"}, [name](std::vector<Value>& a) {
                Value b = a[1].k == VK::Decimal ? a[1] : decFromSigned(std::to_string(a[1].i), 0);
                int c = decCmp(a[0], b);
                return (name == "min" ? c <= 0 : c >= 0) ? a[0] : b;
            });
            if (name == "to_string")
                return bind({}, [](std::vector<Value>& a) { return Value::str(decToString(a[0])); });
            break;
        }

        case VK::BigFloat: {
            if (name == "to_float") return bind({}, [](std::vector<Value>& a) {
                mpfr_t x; mpfr_init2(x, bfPrecision(a[0])); bfSet(x, a[0]);
                double d = mpfr_get_d(x, MPFR_RNDN); mpfr_clear(x); return Value::floating(d);
            });
            if (name == "to_int") return bind({}, [](std::vector<Value>& a) {
                mpfr_t x; mpfr_init2(x, bfPrecision(a[0])); bfSet(x, a[0]);
                int64_t i = mpfr_get_sj(x, MPFR_RNDZ); mpfr_clear(x); return Value::integer(i);
            });
            if (name == "to_string") return bind({}, [](std::vector<Value>& a) { return Value::str(a[0].bf); });
            if (name == "precision") return bind({}, [](std::vector<Value>& a) { return Value::integer(a[0].bfPrec); });
            if (name == "abs" || name == "sqrt" || name == "ln" || name == "log" ||
                name == "exp" || name == "sin" || name == "cos" || name == "tan")
                return bind({}, [name](std::vector<Value>& a) { return bfUnary(a[0], name.c_str()); });
            if (name == "pow") return bind({"exp"}, [](std::vector<Value>& a) {
                return bfBinary(a[0], a[1], '^');
            });
            break;
        }

        default:
            break;
    }

    panicHere("value of this type has no member '" + name + "'");
}

// ---------------------------------------------------------------------------
// operators & equality
// ---------------------------------------------------------------------------

static bignum::Big toBigNum(const Value& v) {
    if (v.k == VK::BigInt) {
        bignum::Big b;
        b.neg = v.neg;
        if (v.limbs) b.limbs = *v.limbs;
        else b.limbs.clear();
        return b;
    }
    if (v.k == VK::Int) return bignum::fromI64(v.i);
    panicHere("expected an int or bigint");
    return {};
}

static double numToDouble(const Value& v) {
    if (v.k == VK::BigInt) return std::stod(toBigNum(v).toString());
    if (v.k == VK::Int) return (double)v.i;
    return v.d;
}

static double numToDouble2(const Value& v) {
    if (v.k == VK::Rational) return (double)v.num / (double)v.den;
    return numToDouble(v);
}

// Decompose an Int/BigInt/Rational into an exact (num,den) pair. Returns false
// for Float (callers compare those through double instead).
static bool ratParts(const Value& v, i128& n, i128& d) {
    if (v.k == VK::Rational) { n = v.num; d = v.den; return true; }
    if (v.k == VK::Int)      { n = v.i;   d = 1;     return true; }
    if (v.k == VK::BigInt) {
        bignum::Big b = toBigNum(v);
        i128 x = b.limbs.empty() ? 0 : (i128)(int64_t)b.limbs[0];
        n = b.neg ? -x : x;
        d = 1;
        return true;
    }
    return false;
}

static bool valEq(const Value& a, const Value& b) {
    if (a.k == VK::BigFloat || b.k == VK::BigFloat) {
        auto isnum = [](VK k) {
            return k == VK::BigFloat || k == VK::Decimal || k == VK::Rational ||
                   k == VK::BigInt || k == VK::Int || k == VK::Float;
        };
        return isnum(a.k) && isnum(b.k) && bfCompare(a, b) == 0;
    }
    if (a.k == VK::Complex || b.k == VK::Complex) {
        auto isnum = [](VK k) {
            return k == VK::Complex || k == VK::Int || k == VK::Float ||
                   k == VK::Rational;
        };
        if (isnum(a.k) && isnum(b.k)) return toCplx(a) == toCplx(b);
        return false;
    }
    if (a.k == VK::Decimal || b.k == VK::Decimal) {
        auto isd = [](VK k) { return k == VK::Decimal || k == VK::Int; };
        if (isd(a.k) && isd(b.k)) return decCmp(a, b) == 0;
        return false;
    }
    if (isBuffer(a) || isBuffer(b)) {
        if (isBuffer(a) && isBuffer(b))
            return bytesData(a) == bytesData(b);
        return false;
    }
    if (a.k == VK::Rational || b.k == VK::Rational) {
        if (a.k == VK::Float || b.k == VK::Float)
            return numToDouble2(a) == numToDouble2(b);
        i128 an, ad, bn, bd;
        if (ratParts(a, an, ad) && ratParts(b, bn, bd))
            return an * bd == bn * ad;
    }
    if (a.k != b.k) {
        if ((a.k == VK::Int || a.k == VK::Float || a.k == VK::BigInt) &&
            (b.k == VK::Int || b.k == VK::Float || b.k == VK::BigInt)) {
            if (a.k == VK::BigInt || b.k == VK::BigInt) {
                if (a.k == VK::Float || b.k == VK::Float) {
                    double x = numToDouble(a);
                    double y = numToDouble(b);
                    return x == y;
                }
                return toBigNum(a).compare(toBigNum(b)) == 0;
            }
            double x = a.k == VK::Int ? (double)a.i : a.d;
            double y = b.k == VK::Int ? (double)b.i : b.d;
            return x == y;
        }
        return false;
    }
    switch (a.k) {
        case VK::None:  return true;
        case VK::Bool:  return a.b == b.b;
        case VK::Int:   return a.i == b.i;
        case VK::Float: return a.d == b.d;
        case VK::Complex: return a.re == b.re && a.im == b.im;
        case VK::Decimal: return decCmp(a, b) == 0;
        case VK::BigFloat: return bfCompare(a, b) == 0;
        case VK::BigInt:
            return a.neg == b.neg &&
                   (a.limbs == b.limbs ||
                    (a.limbs && b.limbs && *a.limbs == *b.limbs) ||
                    (!a.limbs && b.limbs && b.limbs->empty()) ||
                    (a.limbs && !b.limbs && a.limbs->empty()));
        case VK::Char:  return a.ch == b.ch;
        case VK::Str:
        case VK::Bytes: return a.s == b.s;
        case VK::Symbol: return a.symbolId == b.symbolId;
        case VK::Slice:
            return a.sliceHasLo == b.sliceHasLo &&
                   a.sliceHasHi == b.sliceHasHi &&
                   a.sliceHasStep == b.sliceHasStep &&
                   (!a.sliceHasLo || a.lo == b.lo) &&
                   (!a.sliceHasHi || a.hi == b.hi) &&
                   (!a.sliceHasStep || a.step == b.step);
        case VK::Ellipsis: return true;
        case VK::List:
        case VK::Tuple:
        case VK::Set:
        case VK::Deque:
            if (a.vec->size() != b.vec->size()) return false;
            for (size_t i = 0; i < a.vec->size(); ++i)
                if (!valEq((*a.vec)[i], (*b.vec)[i])) return false;
            return true;
        case VK::Counter: {
            for (const auto& kv : *a.map) {
                if (kv.second.i == 0) continue;
                bool found = false;
                for (const auto& kv2 : *b.map)
                    if (valEq(kv.first, kv2.first)) {
                        found = (kv.second.i == kv2.second.i);
                        break;
                    }
                if (!found) return false;
            }
            for (const auto& kv : *b.map) {
                if (kv.second.i == 0) continue;
                bool found = false;
                for (const auto& kv2 : *a.map)
                    if (valEq(kv.first, kv2.first) &&
                        kv.second.i == kv2.second.i) { found = true; break; }
                if (!found) return false;
            }
            return true;
        }
        case VK::Dict: {
            if (a.map->size() != b.map->size()) return false;
            for (const auto& kv : *a.map) {
                bool found = false;
                for (const auto& kv2 : *b.map)
                    if (valEq(kv.first, kv2.first) &&
                        valEq(kv.second, kv2.second)) { found = true; break; }
                if (!found) return false;
            }
            return true;
        }
        case VK::Range:
            return a.lo == b.lo && a.hi == b.hi && a.step == b.step &&
                   a.inclusive == b.inclusive;
        case VK::Struct:
            if (a.typeName != b.typeName || a.fields.size() != b.fields.size())
                return false;
            for (size_t i = 0; i < a.fields.size(); ++i)
                if (!valEq(a.fields[i].second, b.fields[i].second))
                    return false;
            return true;
        case VK::Heap:  return a.heap == b.heap;
        case VK::EnumV: {
            if (a.typeName != b.typeName || a.variant != b.variant)
                return false;
            for (size_t i = 0; i < a.payload.size(); ++i)
                if (!valEq(a.payload[i], b.payload[i])) return false;
            return true;
        }
        case VK::Result:
            if (a.variant != b.variant) return false;
            return valEq(a.payload[0], b.payload[0]);
        default:
            return false;
    }
}

bool Interpreter::valuesEqual(const Value& a, const Value& b) {
    return valEq(a, b);
}

static bool valLess(const Value& l, const Value& r) {
    if (l.k == VK::BigFloat || r.k == VK::BigFloat) {
        auto isnum = [](VK k) {
            return k == VK::BigFloat || k == VK::Decimal || k == VK::Rational ||
                   k == VK::BigInt || k == VK::Int || k == VK::Float;
        };
        if (isnum(l.k) && isnum(r.k)) return bfCompare(l, r) < 0;
        panicHere("cannot order these values");
    }
    if (l.k == VK::Decimal || r.k == VK::Decimal) {
        auto isd = [](VK k) { return k == VK::Decimal || k == VK::Int; };
        if (isd(l.k) && isd(r.k)) return decCmp(l, r) < 0;
        panicHere("cannot order these values");
    }
    if (l.k == VK::Rational || r.k == VK::Rational) {
        if (l.k == VK::Float || r.k == VK::Float)
            return numToDouble2(l) < numToDouble2(r);
        i128 ln, ld, rn, rd;
        if (ratParts(l, ln, ld) && ratParts(r, rn, rd))
            return ln * rd < rn * ld;
    }
    if (l.k == VK::Int && r.k == VK::Int) return l.i < r.i;
    if ((l.k == VK::Int || l.k == VK::Float || l.k == VK::BigInt) &&
        (r.k == VK::Int || r.k == VK::Float || r.k == VK::BigInt)) {
        if (l.k == VK::BigInt || r.k == VK::BigInt) {
            if (l.k == VK::Float || r.k == VK::Float)
                return numToDouble(l) < numToDouble(r);
            return toBigNum(l).compare(toBigNum(r)) < 0;
        }
        double x = l.k == VK::Int ? (double)l.i : l.d;
        double y = r.k == VK::Int ? (double)r.i : r.d;
        return x < y;
    }
    if ((l.k == VK::Str || l.k == VK::Symbol) &&
        (r.k == VK::Str || r.k == VK::Symbol)) return l.s < r.s;
    if (isBuffer(l) && isBuffer(r))         return bytesData(l) < bytesData(r);
    if (l.k == VK::Char && r.k == VK::Char) return l.ch < r.ch;
    if (l.k == VK::Bool && r.k == VK::Bool) return (int)l.b < (int)r.b;
    panicHere("cannot order these values");
}

Value Interpreter::compareOne(const std::string& op, const Value& l,
                              const Value& r) {
    if (l.k == VK::Struct || l.k == VK::Heap) {
        static const std::
            unordered_map<std::string, std::string>
                CMPM = {{"<", "lt"}, {"<=", "le"}, {">", "gt"},
                        {">=", "ge"}, {"==", "eq"}, {"!=", "neq"}};
        const std::string& tn =
            l.k == VK::Heap ? l.heap->typeName : l.typeName;
        auto nm = CMPM.find(op);
        if (nm != CMPM.end()) {
            bool have = false;
            auto si = structs_.find(tn);
            if (si != structs_.end())
                for (const auto& m : si->second->body)
                    if (m->kind == ast::StKind::FuncDef && m->name == nm->second)
                        have = true;
            if (!have)
                for (const auto& imp : impls_) {
                    if (imp.typeName != tn) continue;
                    if (imp.methods.count(nm->second)) have = true;
                }
            if (have)
                return invokeMethod(l, nm->second, {r}, {}, globals_, 0, 0,
                                    nullptr);
        }
    }
    if (op == "==") return Value::boolean(valEq(l, r));
    if (op == "!=") return Value::boolean(!valEq(l, r));
    if (op == "<")  return Value::boolean(valLess(l, r));
    if (op == ">")  return Value::boolean(valLess(r, l));
    if (op == "<=") return Value::boolean(valLess(l, r) || valEq(l, r));
    if (op == ">=") return Value::boolean(!valLess(l, r));
    panicHere("unknown comparison '" + op + "'");
}

bool Interpreter::evalCmpChain(const Expr& b, Env env) {
    std::vector<const Expr*> operands;
    std::vector<std::string> ops;
    const Expr* cur = &b;
    while (cur->kind == ast::ExKind::Binary && isCmpOp(cur->op)) {
        ops.push_back(cur->op);
        operands.push_back(cur->rhs.get());
        cur = cur->lhs.get();
    }
    operands.push_back(cur);
    std::reverse(operands.begin(), operands.end());
    std::reverse(ops.begin(), ops.end());

    Value prev = eval(*operands[0], env);
    for (size_t k = 0; k < ops.size(); ++k) {
        Value next = eval(*operands[k + 1], env);
        if (!truthy(compareOne(ops[k], prev, next))) return false;
        prev = std::move(next);
    }
    return true;
}

bool Interpreter::hasStructMethod(const Value& v, const std::string& name) {
    if (v.k != VK::Struct && v.k != VK::Heap) return false;
    const std::string& tn = v.k == VK::Heap ? v.heap->typeName : v.typeName;
    auto si = structs_.find(tn);
    auto candidates = magicMethodCandidates(name);
    if (si != structs_.end())
        for (const auto& m : si->second->body)
            if (m->kind == ast::StKind::FuncDef &&
                std::find(candidates.begin(), candidates.end(), m->name) != candidates.end()) return true;
    for (const auto& imp : impls_)
        if (imp.typeName == tn)
            for (const auto& candidate : candidates)
                if (imp.methods.count(candidate)) return true;
    return false;
}

int Interpreter::structMethodArity(const Value& v, const std::string& name) {
    if (v.k != VK::Struct && v.k != VK::Heap) return -1;
    const std::string& tn = v.k == VK::Heap ? v.heap->typeName : v.typeName;
    const Stmt* method = nullptr;
    auto si = structs_.find(tn);
    if (si != structs_.end())
        for (const auto& m : si->second->body)
            if (m->kind == ast::StKind::FuncDef && m->name == name) {
                method = m.get();
                break;
            }
    if (!method)
        for (auto it = impls_.rbegin(); it != impls_.rend(); ++it) {
            if (it->typeName != tn) continue;
            auto mi = it->methods.find(name);
            if (mi != it->methods.end()) { method = mi->second; break; }
        }
    if (!method) return -1;
    int n = 0;
    for (const auto& p : method->params)
        if (!p.selfParam) ++n;
    return n;
}

Value Interpreter::binop(const std::string& op, const Value& l, const Value& r,
                         int line, int col) {
    // `@` is the matrix-product operator (PEP 465). Scalars are never valid
    // operands, so reject them before the numeric paths with a specific code.
    if (op == "@") {
        auto num = [](VK k) {
            return k == VK::Int || k == VK::Float || k == VK::BigInt ||
                   k == VK::Rational;
        };
        if (num(l.k) || num(r.k))
            panicHere("E-MATMUL-SCALAR: '@' requires matrix/vector operands "
                      "(use '*' for element-wise multiplication)");
    }
    // User-declared `infix fn` operators use the ordinary function calling
    // convention. Keeping this dispatch here means custom operators share
    // closures, exceptions, and return-value behavior with normal calls.
    auto custom = funcs_.find(op);
    if (custom != funcs_.end() && custom->second->isInfix)
        return runFunc(custom->second, {l, r}, {}, globals_);
    static const std::unordered_map<std::string, std::string> ARITH = {
        {"+", "add"}, {"-", "sub"}, {"*", "mul"}, {"/", "div"},
        {"%", "mod"}, {"@", "matmul"}};
    if (l.k == VK::Struct || l.k == VK::Heap) {
        auto nm = ARITH.find(op);
        if (nm != ARITH.end()) {
            // `@` also accepts the Python-style dunder spelling.
            std::string meth = nm->second;
            if (op == "@" && !hasStructMethod(l, meth) &&
                hasStructMethod(l, "__matmul__"))
                meth = "__matmul__";
            if (hasStructMethod(l, meth))
                return invokeMethod(l, meth, {r}, {}, globals_, line, col,
                                    nullptr);
        }
    }
    // Reflected fallback: when the left operand has no operator hook, ask the
    // right operand for its `r_*`/`__R*` hook with the original left value.
    auto nm = ARITH.find(op);
    if (nm != ARITH.end() && (r.k == VK::Struct || r.k == VK::Heap)) {
        std::string reflected = "r_" + nm->second;
        if (hasStructMethod(r, reflected))
            return invokeMethod(r, reflected, {l}, {}, globals_, line, col,
                                nullptr);
    }

    // Native-compatible numeric list matrix product. Nominal structs still
    // use the MatMul trait dispatch above; plain numeric vectors/matrices use
    // NumPy-style rank promotion here so tree/VM and native paths agree.
    if (op == "@" && l.k == VK::List && r.k == VK::List) {
        auto scalar = [](const Value& v) {
            if (v.k == VK::Int) return static_cast<double>(v.i);
            if (v.k == VK::Float) return v.d;
            panicHere("matmul expects numeric lists");
            return 0.0;
        };
        auto matrix = [](const Value& v) {
            return !v.vec->empty() && (*v.vec)[0].k == VK::List;
        };
        bool lm = matrix(l), rm = matrix(r);
        if (!lm && !rm) {
            if (l.vec->size() != r.vec->size()) panicHere("matmul dimension mismatch");
            double acc = 0.0;
            for (size_t i = 0; i < l.vec->size(); ++i)
                acc += scalar((*l.vec)[i]) * scalar((*r.vec)[i]);
            return Value::floating(acc);
        }
        if (lm && !rm) {
            std::vector<Value> out;
            for (const auto& row : *l.vec) {
                if (row.k != VK::List || row.vec->size() != r.vec->size())
                    panicHere("matmul dimension mismatch");
                double acc = 0.0;
                for (size_t k = 0; k < r.vec->size(); ++k)
                    acc += scalar((*row.vec)[k]) * scalar((*r.vec)[k]);
                out.push_back(Value::floating(acc));
            }
            return Value::list(std::move(out));
        }
        if (!lm && rm) {
            if (l.vec->size() != r.vec->size()) panicHere("matmul dimension mismatch");
            size_t cols = r.vec->empty() ? 0 : (*r.vec)[0].vec->size();
            std::vector<Value> out;
            for (size_t j = 0; j < cols; ++j) {
                double acc = 0.0;
                for (size_t k = 0; k < r.vec->size(); ++k) {
                    if ((*r.vec)[k].k != VK::List || (*r.vec)[k].vec->size() != cols)
                        panicHere("matmul ragged matrix");
                    acc += scalar((*l.vec)[k]) * scalar((*r.vec)[k].vec->at(j));
                }
                out.push_back(Value::floating(acc));
            }
            return Value::list(std::move(out));
        }
        size_t inner = l.vec->empty() ? 0 : (*l.vec)[0].vec->size();
        if (r.vec->size() != inner) panicHere("matmul dimension mismatch");
        size_t cols = r.vec->empty() ? 0 : (*r.vec)[0].vec->size();
        std::vector<Value> out;
        for (const auto& row : *l.vec) {
            if (row.k != VK::List || row.vec->size() != inner)
                panicHere("matmul ragged matrix");
            std::vector<Value> outRow;
            for (size_t j = 0; j < cols; ++j) {
                double acc = 0.0;
                for (size_t k = 0; k < inner; ++k) {
                    if ((*r.vec)[k].k != VK::List || (*r.vec)[k].vec->size() != cols)
                        panicHere("matmul ragged matrix");
                    acc += scalar((*row.vec)[k]) * scalar((*r.vec)[k].vec->at(j));
                }
                outRow.push_back(Value::floating(acc));
            }
            out.push_back(Value::list(std::move(outRow)));
        }
        return Value::list(std::move(out));
    }

    auto numL = [&]() { return l.k == VK::Int ? (double)l.i : l.d; };
    auto numR = [&]() { return r.k == VK::Int ? (double)r.i : r.d; };
    auto isBig = [](VK k) { return k == VK::BigInt; };
    auto bigRes = [](bignum::Big b) -> Value {
        Value v;
        v.k = VK::BigInt;
        v.neg = b.neg;
        v.limbs = std::make_shared<std::vector<uint64_t>>(std::move(b.limbs));
        return v;
    };

    if (l.k == VK::BigFloat || r.k == VK::BigFloat) {
        if (op == "==" || op == "!=")
            return Value::boolean((op == "==") == (bfCompare(l, r) == 0));
        if (op == "<")  return Value::boolean(bfCompare(l, r) < 0);
        if (op == ">")  return Value::boolean(bfCompare(l, r) > 0);
        if (op == "<=") return Value::boolean(bfCompare(l, r) <= 0);
        if (op == ">=") return Value::boolean(bfCompare(l, r) >= 0);
        if (op == "+") return bfBinary(l, r, '+');
        if (op == "-") return bfBinary(l, r, '-');
        if (op == "*") return bfBinary(l, r, '*');
        if (op == "/") return bfBinary(l, r, '/');
        if (op == "**") return bfBinary(l, r, '^');
        panicHere("unsupported operator on BigFloat");
    }

    // M6 complex arithmetic: any numeric operand promotes to complex.
    if (l.k == VK::Complex || r.k == VK::Complex) {
        if (op == "@")
            panicHere("E-MATMUL-SCALAR: '@' requires matrix/vector operands "
                      "(use '*' for element-wise multiplication)");
        std::complex<double> x = toCplx(l), y = toCplx(r);
        if (op == "+") return fromCplx(x + y);
        if (op == "-") return fromCplx(x - y);
        if (op == "*") return fromCplx(x * y);
        if (op == "/") {
            if (y == std::complex<double>(0.0, 0.0))
                panicHere("complex division by zero");
            return fromCplx(x / y);
        }
        if (op == "**") return fromCplx(std::pow(x, y));
        panicHere("unsupported operator on complex");
    }

    // M6 decimal arithmetic: exact +,-,* and precision-bounded /. Mixing a
    // decimal with a float is rejected (explicit conversion only); Int operands
    // are promoted to Decimal.
    if (l.k == VK::Decimal || r.k == VK::Decimal) {
        auto asDec = [](const Value& v) -> Value {
            if (v.k == VK::Decimal) return v;
            if (v.k == VK::Int) return decFromSigned(std::to_string(v.i), 0);
            panicHere("decimal: implicit mixing with float/other is not allowed; "
                      "convert explicitly");
            return Value::none();
        };
        if (op == "==" || op == "!=")
            return Value::boolean((op == "==") == (decCmp(l, r) == 0));
        if (op == "<")  return Value::boolean(decCmp(l, r) < 0);
        if (op == ">")  return Value::boolean(decCmp(l, r) > 0);
        if (op == "<=") return Value::boolean(decCmp(l, r) <= 0);
        if (op == ">=") return Value::boolean(decCmp(l, r) >= 0);
        Value x = asDec(l), y = asDec(r);
        if (op == "+") return decAdd(x, y);
        if (op == "-") return decSub(x, y);
        if (op == "*") return decMul(x, y);
        if (op == "/") return decDiv(x, y);
        if (op == "**") {
            if (r.k != VK::Int) panicHere("decimal: exponent must be an int");
            return decPowInt(x, r.i);
        }
        panicHere("unsupported operator on decimal");
    }

    // Phase 2 exact rational arithmetic: Rational with Int/BigInt/Rational.
    // A Float operand demotes the whole expression to float.
    if ((l.k == VK::Rational || r.k == VK::Rational) &&
        !(l.k == VK::Str || r.k == VK::Str)) {
        auto ratNorm = [](i128 n, i128 d) -> Value {
            if (d == 0) panicHere("rational: zero denominator");
            if (d < 0) { n = -n; d = -d; }
            i128 x = n < 0 ? -n : n, y = d;
            while (y) { i128 t = y; y = x % y; x = t; }
            if (x) { n /= x; d /= x; }
            if (n > INT64_MAX || n < INT64_MIN || d > INT64_MAX)
                panicHere("rational: result out of range");
            Value v; v.k = VK::Rational;
            v.num = (int64_t)n;
            v.den = (int64_t)d;
            return v;
        };
        if (l.k == VK::Float || r.k == VK::Float) {
            double x = numToDouble2(l), y = numToDouble2(r);
            if (op == "+") return Value::floating(x + y);
            if (op == "-") return Value::floating(x - y);
            if (op == "*") return Value::floating(x * y);
            if (op == "/") {
                if (y == 0.0) panicHere("division by zero");
                return Value::floating(x / y);
            }
            if (op == "//") return Value::floating(std::floor(x / y));
            if (op == "%")
                return Value::floating(std::fmod(std::fmod(x, y) + y, y));
            if (op == "**") return Value::floating(std::pow(x, y));
        }
        i128 ln, ld, rn, rd;
        ratParts(l, ln, ld);
        ratParts(r, rn, rd);
        if (op == "+") return ratNorm(ln * rd + rn * ld, ld * rd);
        if (op == "-") return ratNorm(ln * rd - rn * ld, ld * rd);
        if (op == "*") return ratNorm(ln * rn, ld * rd);
        if (op == "/") {
            if (rn == 0) panicHere("division by zero");
            return ratNorm(ln * rd, ld * rn);
        }
        if (op == "//") {
            if (rn == 0) panicHere("division by zero");
            i128 a = ln * rd, b = ld * rn;
            i128 q = a / b;
            if (a % b != 0 && ((a < 0) != (b < 0))) --q;
            return Value::integer((int64_t)q);
        }
        if (op == "%") {
            if (rn == 0) panicHere("modulo by zero");
            i128 a = ln * rd, b = ld * rn;
            i128 q = a / b;
            if (a % b != 0 && ((a < 0) != (b < 0))) --q;
            return ratNorm(a - q * b, ld * rd);
        }
        if (op == "**") {
            if (r.k != VK::Int) {
                double x = numToDouble2(l), y = numToDouble2(r);
                return Value::floating(std::pow(x, y));
            }
            int64_t e = r.i;
            bool neg = e < 0;
            uint64_t ue = neg ? (uint64_t)(-(e + 1)) + 1 : (uint64_t)e;
            i128 n = 1, d = 1;
            for (uint64_t i = 0; i < ue; ++i) { n *= ln; d *= ld; }
            if (neg) { i128 t = n; n = d; d = t; }
            return ratNorm(n, d);
        }
    }

    if (op == "+") {
        if (isBig(l.k) || isBig(r.k)) {
            if (l.k == VK::Str || r.k == VK::Str)
                return Value::str(l.k == VK::Str ? l.s + toStr(r)
                                                 : toStr(l) + r.s);
            return bigRes(toBigNum(l).add(toBigNum(r)));
        }
        if (l.k == VK::Int && r.k == VK::Int)
            return Value::integer(checkedInt(i128(l.i) + i128(r.i)));
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float))
            return Value::floating(numL() + numR());
        if (l.k == VK::Str && r.k == VK::Str) return Value::str(l.s + r.s);
        if (l.k == VK::Str && r.k == VK::Char)
            return Value::str(l.s + toStr(r));
        if (l.k == VK::Char && r.k == VK::Str)
            return Value::str(toStr(l) + r.s);
        if (l.k == VK::Char && r.k == VK::Char)
            return Value::str(toStr(l) + toStr(r));
        if (l.k == VK::List && r.k == VK::List) {
            std::vector<Value> out = *l.vec;
            for (auto& el : *r.vec) out.push_back(el);
            return Value::list(std::move(out));
        }
        if (isBuffer(l) && isBuffer(r)) {
            std::string out = bytesData(l) + bytesData(r);
            if (l.k == VK::ByteArray || r.k == VK::ByteArray)
                return Value::byteArray(std::move(out));
            Value v = Value::str(std::move(out));
            v.k = VK::Bytes;
            return v;
        }
        if (l.k == VK::Counter && r.k == VK::Counter) {
            Value c = Value::counter();
            auto addKey = [&](const Value& key, int64_t delta) {
                for (auto& kv : *c.map)
                    if (valEq(kv.first, key)) {
                        kv.second = Value::integer(kv.second.i + delta);
                        return;
                    }
                c.map->push_back({key, Value::integer(delta)});
            };
            for (auto& kv : *l.map) addKey(kv.first, kv.second.i);
            for (auto& kv : *r.map) addKey(kv.first, kv.second.i);
            std::vector<std::pair<Value, Value>> keep;
            for (auto& kv : *c.map)
                if (kv.second.i > 0) keep.push_back(kv);
            *c.map = std::move(keep);
            return c;
        }
    }
    if (op == "-") {
        if (isBig(l.k) || isBig(r.k))
            return bigRes(toBigNum(l).sub(toBigNum(r)));
        if (l.k == VK::Int && r.k == VK::Int)
            return Value::integer(checkedInt(i128(l.i) - i128(r.i)));
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float))
            return Value::floating(numL() - numR());
        if (l.k == VK::Counter && r.k == VK::Counter) {
            Value c = Value::counter();
            for (auto& kv : *l.map) c.map->push_back(kv);
            auto subKey = [&](const Value& key, int64_t delta) {
                for (auto& kv : *c.map)
                    if (valEq(kv.first, key)) {
                        kv.second = Value::integer(kv.second.i - delta);
                        return;
                    }
                c.map->push_back({key, Value::integer(-delta)});
            };
            for (auto& kv : *r.map) subKey(kv.first, kv.second.i);
            std::vector<std::pair<Value, Value>> keep;
            for (auto& kv : *c.map)
                if (kv.second.i > 0) keep.push_back(kv);
            *c.map = std::move(keep);
            return c;
        }
    }
    if (op == "*") {
        if (isBig(l.k) || isBig(r.k)) {
            return bigRes(toBigNum(l).mul(toBigNum(r)));
        }
        if (l.k == VK::Int && r.k == VK::Int)
            return Value::integer(checkedInt(i128(l.i) * i128(r.i)));
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float))
            return Value::floating(numL() * numR());
        if (l.k == VK::Str && r.k == VK::Int) {
            std::string out;
            for (int64_t n = 0; n < r.i; ++n) out += l.s;
            return Value::str(out);
        }
        if (l.k == VK::List && r.k == VK::Int) {
            std::vector<Value> out;
            for (int64_t n = 0; n < r.i; ++n)
                for (auto& el : *l.vec) out.push_back(el);
            return Value::list(std::move(out));
        }
        if (isBuffer(l) && r.k == VK::Int) {
            std::string base = bytesData(l), out;
            for (int64_t n = 0; n < r.i; ++n) out += base;
            if (l.k == VK::ByteArray) return Value::byteArray(std::move(out));
            Value v = Value::str(std::move(out));
            v.k = VK::Bytes;
            return v;
        }
    }
    if (op == "/") {
        if (isBig(l.k) || isBig(r.k)) {
            double x = numToDouble(l), y = numToDouble(r);
            if (y == 0.0) panicHere("division by zero");
            return Value::floating(x / y);
        }
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float)) {
            if (numR() == 0.0) panicHere("division by zero");
            return Value::floating(numL() / numR());
        }
    }
    if (op == "//") {
        if (isBig(l.k) || isBig(r.k)) {
            bignum::Big q = toBigNum(l).div(toBigNum(r));
            // div() already applies floor semantics
            return bigRes(q);
        }
        if (l.k == VK::Int && r.k == VK::Int) {
            if (r.i == 0) panicHere("division by zero");
            i128 q = i128(l.i) / i128(r.i);
            i128 rem = i128(l.i) % i128(r.i);
            if (rem != i128(0) && ((l.i < 0) != (r.i < 0))) --q;
            return Value::integer(checkedInt(q));
        }
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float)) {
            double d = std::floor(numL() / numR());
            return Value::floating(d);
        }
    }
    if (op == "%") {
        if (isBig(l.k) || isBig(r.k)) {
            bignum::Big m = toBigNum(r);
            if (m.zero()) panicHere("modulo by zero");
            return bigRes(toBigNum(l).mod(m));
        }
        if (l.k == VK::Int && r.k == VK::Int) {
            if (r.i == 0) panicHere("modulo by zero");
            i128 mres = i128(l.i) % i128(r.i);
            if (mres != i128(0) && ((l.i < 0) != (r.i < 0))) mres += i128(r.i);
            return Value::integer(checkedInt(mres));
        }
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float))
            return Value::floating(std::fmod(std::fmod(numL(), numR()) +
                                                 numR(),
                                             numR()));
    }
    if (op == "**") {
        if (isBig(l.k) || isBig(r.k)) {
            bignum::Big e = toBigNum(r);
            if (e.neg) return bigRes(toBigNum(l).pow(0));
            uint64_t ee = e.limbs.empty() ? 0 : e.limbs[0];
            return bigRes(toBigNum(l).pow(ee));
        }
        if (l.k == VK::Int && r.k == VK::Int && r.i >= 0) {
            int64_t p;
            ipow64(l.i, r.i, p);
            return Value::integer(p);
        }
        if ((l.k == VK::Int || l.k == VK::Float) &&
            (r.k == VK::Int || r.k == VK::Float))
            return Value::floating(std::pow(numL(), numR()));
    }
    if (op == "<<") {
        if (isBig(l.k) || isBig(r.k)) {
            if (l.k == VK::BigInt && r.k == VK::Int)
                return bigRes(toBigNum(l).shlBits(checkedBigIntShift(r.i, "<<")));
            if (l.k == VK::Int && r.k == VK::Int)
                return bigRes(bignum::fromI64(l.i).shlBits(checkedBigIntShift(r.i, "<<")));
            panicHere("'<<' requires integer operands and a non-negative shift");
        }
        if (l.k == VK::Int && r.k == VK::Int && r.i >= 0 && r.i < 63)
            return Value::integer((int64_t)((uint64_t)l.i << r.i));
    }
    if (op == ">>") {
        if (isBig(l.k) || isBig(r.k)) {
            if (l.k == VK::BigInt && r.k == VK::Int)
                return bigRes(toBigNum(l).shrBits(checkedBigIntShift(r.i, ">>")));
            if (l.k == VK::Int && r.k == VK::Int)
                return bigRes(bignum::fromI64(l.i).shrBits(checkedBigIntShift(r.i, ">>")));
            panicHere("'>>' requires integer operands and a non-negative shift");
        }
        if (l.k == VK::Int && r.k == VK::Int && r.i >= 0 && r.i < 63)
            return Value::integer(l.i >> r.i);
    }
    if (op == "&") {
        if (isBig(l.k) || isBig(r.k))
            return bigRes(bignum::bitwiseOp(toBigNum(l), toBigNum(r), '&'));
        if (l.k == VK::Int && r.k == VK::Int) return Value::integer(l.i & r.i);
    }
    if (op == "|") {
        if (isBig(l.k) || isBig(r.k))
            return bigRes(bignum::bitwiseOp(toBigNum(l), toBigNum(r), '|'));
        if (l.k == VK::Int && r.k == VK::Int) return Value::integer(l.i | r.i);
        if (l.k == VK::Set && r.k == VK::Set) {
            std::vector<Value> out = *l.vec;
            for (auto& el : *r.vec) {
                bool found = false;
                for (auto& o : out)
                    if (valEq(o, el)) { found = true; break; }
                if (!found) out.push_back(el);
            }
            return makeSet(std::move(out));
        }
    }
    if (op == "^") {
        if (isBig(l.k) || isBig(r.k))
            return bigRes(bignum::bitwiseOp(toBigNum(l), toBigNum(r), '^'));
        if (l.k == VK::Int && r.k == VK::Int) return Value::integer(l.i ^ r.i);
    }

    if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" ||
        op == ">=")
        return compareOne(op, l, r);

    panicHere("unsupported operand types for '" + op + "'");
}

// ---------------------------------------------------------------------------
// constructors / iteration / patterns
// ---------------------------------------------------------------------------

Value Interpreter::makeStruct(const std::string& name,
                              const std::vector<ast::CallArg>& args, Env env) {
    auto si = structs_.find(name);
    if (si == structs_.end()) panicHere("unknown struct '" + name + "'");
    const Stmt& sd = *si->second;

    std::vector<const ast::CallArg*> positional;
    for (const auto& a : args)
        if (a.name.empty()) positional.push_back(&a);

    Value v = Value::structV(name);
    size_t pi = 0;
    for (const auto& fd : sd.fields) {
        bool done = false;
        for (const auto& a : args) {
            if (!a.name.empty() && a.name == fd.name) {
                v.fields.emplace_back(fd.name, eval(*a.value, env));
                done = true;
                break;
            }
        }
        if (done) continue;
        if (pi < positional.size()) {
            v.fields.emplace_back(fd.name, eval(*positional[pi]->value, env));
            ++pi;
            continue;
        }
        if (fd.defaultValue)
            v.fields.emplace_back(fd.name, eval(*fd.defaultValue, env));
        else if (auto def = containerDefaultFor(fd.type))
            v.fields.emplace_back(fd.name, std::move(*def));
        else
            v.fields.emplace_back(fd.name, Value::none());
    }
    return v;
}

std::optional<Value> Interpreter::containerDefaultFor(const ast::TypeP& t) {
    if (!t) return std::nullopt;
    if (t->kind == ast::TyKind::Name) {
        if (t->name == "dict") return Value::dict();
        if (t->name == "list") return Value::list();
        if (t->name == "set") return Value::set({});
    }
    if (t->kind == ast::TyKind::Optional) {
        auto inner = containerDefaultFor(t->inner);
        if (inner) return *inner;
    }
    return std::nullopt;
}

Value Interpreter::makeHeapValue(const std::string& name,
                                 const std::vector<ast::CallArg>& args,
                                 Env env) {
    auto si = structs_.find(name);
    if (si == structs_.end()) panicHere("unknown struct '" + name + "'");
    const Stmt& sd = *si->second;

    auto hobj = std::make_shared<HeapObj>();
    hobj->typeName = name;
    registerHeapObject(hobj);
    // Cycle collection remains opt-in, but once enabled it also runs
    // periodically so long-lived programs do not need to remember an explicit
    // gc_collect() call. The threshold is deliberately coarse: the registry
    // already uses weak handles, and the collection itself is serialized by
    // gcM_ so worker threads cannot run overlapping graph scans.
    if (gcEnabled_) {
        constexpr uint64_t kGcAllocationThreshold = 256;
        const uint64_t allocated = gcAllocations_.fetch_add(1, std::memory_order_relaxed) + 1;
        uint64_t observed = allocated;
        if (allocated >= kGcAllocationThreshold &&
            gcAllocations_.compare_exchange_strong(observed, 0,
                                                    std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(gcM_);
            collectHeapCycles();
        }
    }
    for (const auto& fd : sd.fields) {
        if (fd.weak) hobj->weakFields.push_back(fd.name);
        const ast::CallArg* arg = nullptr;
        for (const auto& a : args)
            if (a.name == fd.name) { arg = &a; break; }
        if (arg)
            hobj->fields.emplace_back(fd.name, eval(*arg->value, env));
        else if (fd.defaultValue)
            hobj->fields.emplace_back(fd.name,
                                      eval(*fd.defaultValue, env));
        else if (auto def = containerDefaultFor(fd.type))
            hobj->fields.emplace_back(fd.name, std::move(*def));
        else
            hobj->fields.emplace_back(fd.name, Value::none());
    }
    Value v;
    v.k = VK::Heap;
    v.heap = std::move(hobj);
    return v;
}

Value Interpreter::makeEnumV(const std::string& enumName,
                             const std::string& variant,
                             const std::vector<ast::CallArg>& args, Env env,
                             int line, int col) {
    (void)line;
    (void)col;
    auto ei = enums_.find(enumName);
    if (ei == enums_.end())
        panicHere("unknown enum '" + enumName + "'");
    const ast::Variant* vd = nullptr;
    for (const auto& var : ei->second->variants)
        if (var.name == variant) { vd = &var; break; }
    if (!vd)
        panicHere("enum '" + enumName + "' has no variant '" + variant + "'");

    std::vector<const ast::CallArg*> positional;
    for (const auto& a : args)
        if (a.name.empty()) positional.push_back(&a);

    Value v = Value::enumV(enumName, variant);
    size_t pi = 0;
    Env eenv = env ? env : globals_;
    for (const auto& pd : vd->payload) {
        bool done = false;
        for (const auto& a : args) {
            if (!a.name.empty() && a.name == pd.name) {
                v.payload.push_back(eval(*a.value, eenv));
                done = true;
                break;
            }
        }
        if (done) continue;
        if (pi < positional.size()) {
            v.payload.push_back(eval(*positional[pi]->value, eenv));
            ++pi;
            continue;
        }
        panicHere("missing payload '" + pd.name + "' for " + enumName + "." +
                  variant);
    }
    return v;
}

void Interpreter::iterateSeq(const Value& seq,
                             const std::function<bool(Value&, Env&)>& body,
                             Env env, bool dictPairs) {
    if (seq.k == VK::Gen && seq.genState) {
        Value item;
        while (seq.genState->next(item)) {
            Env child = makeChild(env);
            if (!body(item, child)) return;
        }
        return;
    }
    switch (seq.k) {
        case VK::None:
            // Go/Python-style none iteration is an empty sequence.
            return;
        case VK::Range: {
            int64_t hiEff = seq.hi < 0 ? 9007199254740992LL : seq.hi;
            int64_t end = seq.inclusive ? hiEff + 1 : hiEff;
            if (seq.step <= 0) panicHere("range step must be positive");
            for (int64_t x = seq.lo; x < end; x += seq.step) {
                Env child = makeChild(env);
                Value item = Value::integer(x);
                if (!body(item, child)) return;
            }
            return;
        }
        case VK::List:
        case VK::Set:
        case VK::Tuple:
        case VK::Gen: {
            // Iterate the shared backing vector directly.  A shallow Value
            // copy still shares this storage, so snapshotting here would
            // hide mutations made by the loop body from later iterations.
            for (size_t i = 0; i < seq.vec->size(); ++i) {
                Env child = makeChild(env);
                if (!body((*seq.vec)[i], child)) return;
            }
            return;
        }
        case VK::Dict: {
            std::vector<Value> items;
            for (auto& kv : *seq.map)
                items.push_back(dictPairs ? Value::tuple({kv.first, kv.second})
                                          : kv.first);
            for (auto& item : items) {
                Env child = makeChild(env);
                if (!body(item, child)) return;
            }
            return;
        }
        case VK::Str: {
            for (char c : seq.s) {
                Env child = makeChild(env);
                Value item = Value::chr((char32_t)(unsigned char)c);
                if (!body(item, child)) return;
            }
            return;
        }
        case VK::Bytes: {
            for (char c : seq.s) {
                Env child = makeChild(env);
                Value item =
                    Value::integer((int64_t)(unsigned char)c);
                if (!body(item, child)) return;
            }
            return;
        }
        case VK::ByteArray:
        case VK::View: {
            std::string data = bytesData(seq);
            for (char c : data) {
                Env child = makeChild(env);
                Value item = Value::integer((int64_t)(unsigned char)c);
                if (!body(item, child)) return;
            }
            return;
        }
        case VK::Deque: {
            for (size_t i = 0; i < seq.vec->size(); ++i) {
                Env child = makeChild(env);
                if (!body((*seq.vec)[i], child)) return;
            }
            return;
        }
        case VK::Counter: {
            std::vector<Value> keys;
            for (auto& kv : *seq.map)
                if (kv.second.i != 0) keys.push_back(kv.first);
            for (auto& key : keys) {
                Env child = makeChild(env);
                if (!body(key, child)) return;
            }
            return;
        }
        case VK::Chan: {
            for (;;) {
                auto s = seq.chan->recv();
                if (!s.got) return;
                Env child = makeChild(env);
                if (!body(s.v, child)) return;
            }
        }
        case VK::Struct:
        case VK::Heap: {
            // Prefer iter() as a factory, then repeatedly call next(). A type
            // may still implement next() directly for the compact form.
            Value selfCopy = seq;
            if (hasStructMethod(selfCopy, "iter"))
                selfCopy = invokeMethod(selfCopy, "iter", {}, {}, env, 0, 0,
                                        nullptr);
            for (;;) {
                Value nv = invokeMethod(selfCopy, "next", {}, {}, env, 0, 0,
                                        &selfCopy);
                if (nv.isNone()) return;
                Env child = makeChild(env);
                if (!body(nv, child)) return;
            }
        }
        default:
            panicHere("value is not iterable");
    }
}

bool Interpreter::matchPat(const ast::Pat& p, const Value& v, Env env) {
    switch (p.kind) {
        case ast::PatKind::Wild:
            return true;

        case ast::PatKind::Never:
            return false;

        case ast::PatKind::Literal: {
            Value lit = eval(*p.literal, env);
            if (lit.k == VK::None) return v.k == VK::None;
            return valEq(lit, v);
        }

        case ast::PatKind::Range: {
            if (v.k != VK::Int && v.k != VK::Float &&
                v.k != VK::Char)
                return false;
            Value lo = eval(*p.lo->literal, env);
            Value hi = eval(*p.hi->literal, env);
            bool geLo, leHi;
            if (v.k == VK::Char) {
                geLo = v.ch >= lo.ch;
                leHi = p.inclusive ? v.ch <= hi.ch : v.ch < hi.ch;
            } else {
                double d = v.k == VK::Int ? (double)v.i : v.d;
                double dl = lo.k == VK::Int ? (double)lo.i : lo.d;
                double dh = hi.k == VK::Int ? (double)hi.i : hi.d;
                geLo = d >= dl;
                leHi = p.inclusive ? d <= dh : d < dh;
            }
            return geLo && leHi;
        }

        case ast::PatKind::Tuple: {
            if (v.k != VK::Tuple && v.k != VK::List) return false;
            if (!p.hasRest && v.vec->size() != p.elems.size())
                return false;
            if (p.hasRest && v.vec->size() < p.elems.size())
                return false;
            const size_t split = std::min(p.restIndex, p.elems.size());
            const size_t suffix = p.hasRest ? p.elems.size() - split : 0;
            for (size_t i = 0; i < p.elems.size(); ++i) {
                const size_t vi = p.hasRest && i >= split
                                      ? v.vec->size() - suffix + (i - split)
                                      : i;
                if (!matchPat(*p.elems[i], (*v.vec)[vi], env)) return false;
            }
            if (p.hasRest && !p.restName.empty() && p.restName != "_") {
                Value rest = v.k == VK::List
                                 ? Value::list({v.vec->begin() + (int)split,
                                                v.vec->end() - (int)suffix})
                                 : Value::tuple({v.vec->begin() + (int)split,
                                                 v.vec->end() - (int)suffix});
                env->vars[p.restName] = rest;
            }
            bindPat(p, v, env);
            return true;
        }

        case ast::PatKind::Ctor: {
            // result ok/err
            if (v.k == VK::Result &&
                (p.ctorName == "ok" || p.ctorName == "err")) {
                if (v.variant != p.ctorName) return false;
                for (size_t i = 0;
                     i < p.fields.size() && i < v.payload.size(); ++i)
                    if (!matchPat(*p.fields[i].pat, v.payload[i], env))
                        return false;
                bindPat(p, v, env);
                return true;
            }
            std::string wantVar = p.ctorName;
            size_t dot = wantVar.rfind('.');
            if (dot != std::string::npos) wantVar = wantVar.substr(dot + 1);
            bool dotted = dot != std::string::npos;

            // struct instance pattern: case Point(x: 0, y)
            if (v.k == VK::Struct || v.k == VK::Heap) {
                const std::string& tn =
                    v.k == VK::Heap ? v.heap->typeName : v.typeName;
                if (tn != wantVar && !(dotted && tn == p.ctorName))
                    return false;
                const std::vector<std::pair<std::string, Value>>& fs =
                    v.k == VK::Heap ? v.heap->fields : v.fields;
                for (size_t i = 0; i < p.fields.size(); ++i) {
                    const auto& pf = p.fields[i];
                    const Value* fv = nullptr;
                    if (!pf.name.empty()) {
                        for (const auto& f : fs)
                            if (f.first == pf.name) { fv = &f.second; break; }
                    } else if (i < fs.size()) {
                        fv = &fs[i].second;
                    }
                    if (!fv || !matchPat(*pf.pat, *fv, env)) return false;
                }
                bindPat(p, v, env);
                return true;
            }

            // enum variant pattern: case Running(pid) / State.Running(pid)
            if (v.k != VK::EnumV) return false;
            auto ei = enums_.find(v.typeName);
            if (ei == enums_.end()) return false;
            const ast::Variant* vd = nullptr;
            for (const auto& var : ei->second->variants)
                if (var.name == v.variant) { vd = &var; break; }
            if (!vd || v.variant != wantVar) return false;
            for (size_t i = 0; i < p.fields.size(); ++i) {
                const auto& pf = p.fields[i];
                size_t slotIdx = SIZE_MAX;
                if (!pf.name.empty()) {
                    for (size_t j = 0; j < vd->payload.size(); ++j)
                        if (vd->payload[j].name == pf.name) {
                            slotIdx = j;
                            break;
                        }
                    if (slotIdx == SIZE_MAX ||
                        slotIdx >= v.payload.size())
                        return false;
                } else {
                    slotIdx = i;
                    if (slotIdx >= v.payload.size()) return false;
                }
                if (!matchPat(*pf.pat, v.payload[slotIdx], env)) return false;
            }
            bindPat(p, v, env);
            return true;
        }

        case ast::PatKind::Slice: {
            // [p1, p2, ..rest] matches a list/tuple with at least the
            // front elements; the rest (if named) binds the remaining items.
            if (v.k != VK::List && v.k != VK::Tuple) return false;
            const auto& items = *v.vec;
            if (!p.hasRest && items.size() != p.elems.size())
                return false;
            if (p.hasRest && items.size() < p.elems.size())
                return false;
            const size_t split = std::min(p.restIndex, p.elems.size());
            const size_t suffix = p.hasRest ? p.elems.size() - split : 0;
            for (size_t i = 0; i < p.elems.size(); ++i) {
                const size_t vi = p.hasRest && i >= split
                                      ? items.size() - suffix + (i - split)
                                      : i;
                if (!matchPat(*p.elems[i], items[vi], env)) return false;
            }
            if (p.hasRest && !p.restName.empty() && p.restName != "_") {
                Value rest = v.k == VK::List
                                 ? Value::list({items.begin() + (int)split,
                                                items.end() - (int)suffix})
                                 : Value::tuple({items.begin() + (int)split,
                                                 items.end() - (int)suffix});
                env->vars[p.restName] = rest;
            }
            return true;
        }

        case ast::PatKind::Rest:
            return true;

        case ast::PatKind::Or: {
            // p1 | p2 | ...: try each alternative; first match wins.
            for (const auto& alt : p.alts) {
                if (matchPat(*alt, v, env)) return true;
            }
            return false;
        }

        case ast::PatKind::BindAlias: {
            // pat @ name: the sub-pattern must match; then bind the whole
            // subject to the alias name.
            if (!p.aliasSub || !matchPat(*p.aliasSub, v, env)) return false;
            env->vars[p.bindName] = v;
            return true;
        }

        case ast::PatKind::Bind: {
            if (p.bindType && !typeTestMatches(v, p.bindType->name))
                return false;
            // a bare identifier that names a known unit variant acts as a
            // constructor pattern (case Idle:), not a capture
            if (!p.bindType && v.k == VK::EnumV) {
                bool known = false;
                for (const auto& kv : enums_) {
                    for (const auto& var : kv.second->variants)
                        if (var.name == p.bindName) { known = true; break; }
                    if (known) break;
                }
                if (known) return v.variant == p.bindName;
            }
            bindPat(p, v, env);
            return true;
        }

        case ast::PatKind::Ref:
            return p.inner ? matchPat(*p.inner, v, env) : false;
    }
    return false;
}

void Interpreter::bindPat(const ast::Pat& p, const Value& v, Env env) {
    switch (p.kind) {
        case ast::PatKind::Bind:
            if (p.bindName != "_") env->vars[p.bindName] = v;
            return;

        case ast::PatKind::Never:
            return;

        case ast::PatKind::Or:
            for (const auto& alt : p.alts)
                if (matchPat(*alt, v, env)) { bindPat(*alt, v, env); return; }
            return;

        case ast::PatKind::Slice:
            if (!v.vec) return;
            {
                const size_t split = std::min(p.restIndex, p.elems.size());
                const size_t suffix = p.hasRest ? p.elems.size() - split : 0;
                for (size_t i = 0; i < p.elems.size(); ++i) {
                    const size_t vi = p.hasRest && i >= split
                                          ? v.vec->size() - suffix + (i - split)
                                          : i;
                    if (vi < v.vec->size()) bindPat(*p.elems[i], (*v.vec)[vi], env);
                }
            }
            if (!p.restName.empty() && p.restName != "_" && v.vec) {
                const size_t split = std::min(p.restIndex, p.elems.size());
                const size_t suffix = p.hasRest ? p.elems.size() - split : 0;
                Value rest = v.k == VK::List
                                 ? Value::list({v.vec->begin() + (int)split,
                                                v.vec->end() - (int)suffix})
                                 : Value::tuple({v.vec->begin() + (int)split,
                                                 v.vec->end() - (int)suffix});
                env->vars[p.restName] = rest;
            }
            return;

        case ast::PatKind::Rest:
            return;

        case ast::PatKind::BindAlias:
            if (p.aliasSub) bindPat(*p.aliasSub, v, env);
            if (p.bindName != "_") env->vars[p.bindName] = v;
            return;

        case ast::PatKind::Tuple:
            if (!v.vec) return;
            {
                const size_t split = std::min(p.restIndex, p.elems.size());
                const size_t suffix = p.hasRest ? p.elems.size() - split : 0;
                for (size_t i = 0; i < p.elems.size(); ++i) {
                    const size_t vi = p.hasRest && i >= split
                                          ? v.vec->size() - suffix + (i - split)
                                          : i;
                    if (vi < v.vec->size()) bindPat(*p.elems[i], (*v.vec)[vi], env);
                }
            }
            if (!p.restName.empty() && p.restName != "_" && v.vec &&
                p.elems.size() <= v.vec->size()) {
                const size_t split = std::min(p.restIndex, p.elems.size());
                const size_t suffix = p.hasRest ? p.elems.size() - split : 0;
                Value rest = v.k == VK::List
                                 ? Value::list({v.vec->begin() + (int)split,
                                                v.vec->end() - (int)suffix})
                                 : Value::tuple({v.vec->begin() + (int)split,
                                                 v.vec->end() - (int)suffix});
                env->vars[p.restName] = rest;
            }
            return;

        case ast::PatKind::Ctor: {
            // result payloads are positional
            if (v.k == VK::Result) {
                for (size_t i = 0;
                     i < p.fields.size() && i < v.payload.size(); ++i)
                    bindPat(*p.fields[i].pat, v.payload[i], env);
                return;
            }
            // struct instance fields
            if (v.k == VK::Struct || v.k == VK::Heap) {
                const std::vector<std::pair<std::string, Value>>& fs =
                    v.k == VK::Heap ? v.heap->fields : v.fields;
                size_t posIdx = 0;
                for (const auto& pf : p.fields) {
                    if (!pf.name.empty()) {
                        for (const auto& f : fs)
                            if (f.first == pf.name) {
                                bindPat(*pf.pat, f.second, env);
                                break;
                            }
                    } else if (posIdx < fs.size()) {
                        bindPat(*pf.pat, fs[posIdx].second, env);
                        ++posIdx;
                    }
                }
                return;
            }
            // enum variant payload
            if (v.k == VK::EnumV) {
                auto ei = enums_.find(v.typeName);
                const ast::Variant* vd = nullptr;
                if (ei != enums_.end())
                    for (const auto& var : ei->second->variants)
                        if (var.name == v.variant) { vd = &var; break; }
                size_t posIdx = 0;
                for (const auto& pf : p.fields) {
                    if (!pf.name.empty()) {
                        if (!vd) continue;
                        for (size_t j = 0; j < vd->payload.size(); ++j)
                            if (vd->payload[j].name == pf.name) {
                                if (j < v.payload.size())
                                    bindPat(*pf.pat, v.payload[j], env);
                                break;
                            }
                    } else {
                        if (posIdx < v.payload.size())
                            bindPat(*pf.pat, v.payload[posIdx], env);
                        ++posIdx;
                    }
                }
            }
            return;
        }
        case ast::PatKind::Ref:
            if (p.inner) bindPat(*p.inner, v, env);
            return;
        default:
            return;
    }
}

// ---------------------------------------------------------------------------
// lvalues, assignment, deferral
// ---------------------------------------------------------------------------

Value* Interpreter::lvaluePtr(const Expr& e, Env env) {
    switch (e.kind) {
        case ast::ExKind::Ident:
            return env->findRef(e.text);

        case ast::ExKind::Index: {
            Value* base = lvaluePtr(*e.lhs, env);
            if (!base) return nullptr;
            Value idx = eval(*e.rhs, env);
            if (base->k == VK::Weak) *base = lockHeap(*base);
            if (base->k == VK::List || base->k == VK::Set ||
                base->k == VK::Tuple)
                return &(*base->vec)[normIndex((int64_t)base->vec->size(),
                                               idx.i)];
            if (base->k == VK::Dict) {
                for (auto& kv : *base->map)
                    if (valEq(kv.first, idx)) return &kv.second;
                base->map->emplace_back(idx, Value::none());
                return &base->map->back().second;
            }
            return nullptr;
        }

        case ast::ExKind::Member: {
            Value* base = lvaluePtr(*e.lhs, env);
            if (!base) return nullptr;
            if (base->k == VK::Weak) *base = lockHeap(*base);
            if (base->k == VK::Struct || base->k == VK::Heap) {
                std::vector<std::pair<std::string, Value>>& fs =
                    base->k == VK::Heap ? base->heap->fields : base->fields;
                for (auto& f : fs)
                    if (f.first == e.text) return &f.second;
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}

void Interpreter::memberWrite(Value& obj, const std::string& name, Value v,
                              int line, int col) {
    (void)line; (void)col;
    if (obj.k == VK::Struct) {
        for (auto& f : obj.fields)
            if (f.first == name) {
                f.second = std::move(v);
                return;
            }
    } else if (obj.k == VK::Heap) {
        bool weakSlot = false;
        for (const auto& w : obj.heap->weakFields)
            if (w == name) weakSlot = true;
        for (auto& f : obj.heap->fields)
            if (f.first == name) {
                if (weakSlot && v.k == VK::Heap) {
                    Value wv;
                    wv.k = VK::Weak;
                    wv.weak = v.heap;
                    f.second = std::move(wv);
                } else {
                    f.second = std::move(v);
                }
                return;
            }
    }
    panicHere("cannot assign to member '" + name + "'");
}

void Interpreter::bindDecl(const Expr& target, Value v, Env env) {
    switch (target.kind) {
        case ast::ExKind::Ident:
            env->vars[target.text] = std::move(v);
            return;
        case ast::ExKind::Tuple:
        case ast::ExKind::List: {
            if ((v.k == VK::Tuple || v.k == VK::List) &&
                v.vec->size() == target.elems.size()) {
                for (size_t i = 0; i < target.elems.size(); ++i)
                    bindDecl(*target.elems[i], (*v.vec)[i], env);
                return;
            }
            panicHere("cannot destructure declaration value");
        }
        default:
            assignTo(target, std::move(v), env);
            return;
    }
}

void Interpreter::assignTo(const Expr& target, Value v, Env env) {
    switch (target.kind) {
        case ast::ExKind::Ident: {
            if (Value* ref = env->findRef(target.text)) {
                *ref = std::move(v);
                return;
            }
            env->vars[target.text] = std::move(v);
            return;
        }

        case ast::ExKind::Unary:
            // Kirn's v1 pointer/reference runtime is a handle model: `&x` and
            // `&mut x` evaluate to the same lvalue identity as x. Assignment
            // through `*p` therefore delegates to the underlying lvalue; the
            // strict checker enforces whether that handle is mutable.
            if (target.op == "*" && target.rhs) {
                assignTo(*target.rhs, std::move(v), env);
                return;
            }
            panicHere("invalid unary assignment target");

        case ast::ExKind::Tuple:
        case ast::ExKind::List: {
            if ((v.k == VK::Tuple || v.k == VK::List) &&
                v.vec->size() == target.elems.size()) {
                for (size_t i = 0; i < target.elems.size(); ++i)
                    assignTo(*target.elems[i], (*v.vec)[i], env);
                return;
            }
            panicHere("cannot destructure assignment value");
        }

        case ast::ExKind::Index: {
            // Prefer an in-place lvalue so mutations to a member-backed
            // container (e.g. self.buckets[k] = v with value semantics) land
            // in the stored field instead of a discarded copy.
            if (Value* rp = lvaluePtr(*target.lhs, env)) {
                Value idx2 = eval(*target.rhs, env);
                if (rp->k == VK::List || rp->k == VK::Set ||
                    rp->k == VK::Tuple || rp->k == VK::Deque)
                    (*rp->vec)[normIndex((int64_t)rp->vec->size(), idx2.i)] =
                        std::move(v);
                else if (rp->k == VK::ByteArray || rp->k == VK::View) {
                    if (rp->k == VK::View && rp->vreadonly)
                        panicHere("cannot mutate a read-only memoryview");
                    size_t lim = rp->k == VK::View ? rp->vlen : rp->bstr->size();
                    size_t n = normIndex((int64_t)lim, idx2.i);
                    (*rp->bstr)[(rp->k == VK::View ? rp->voff : 0) + n] =
                        (char)(v.i & 0xff);
                }
                else if (rp->k == VK::Dict) {
                    for (auto& kv : *rp->map)
                        if (valEq(kv.first, idx2)) {
                            kv.second = std::move(v);
                            return;
                        }
                    rp->map->emplace_back(std::move(idx2), std::move(v));
                }
                return;
            }
            Value cont = eval(*target.lhs, env);
            if (cont.k == VK::Weak) cont = lockHeap(cont);
            Value idx = eval(*target.rhs, env);
            switch (cont.k) {
                case VK::List:
                case VK::Set:
                case VK::Tuple:
                    (*cont.vec)[normIndex((int64_t)cont.vec->size(), idx.i)] =
                        std::move(v);
                    return;
                case VK::ByteArray:
                case VK::View: {
                    if (cont.k == VK::View && cont.vreadonly)
                        panicHere("cannot mutate a read-only memoryview");
                    size_t lim = cont.k == VK::View ? cont.vlen
                                                    : cont.bstr->size();
                    size_t n = normIndex((int64_t)lim, idx.i);
                    (*cont.bstr)[(cont.k == VK::View ? cont.voff : 0) + n] =
                        (char)(v.i & 0xff);
                    return;
                }
                case VK::Dict:
                    for (auto& kv : *cont.map)
                        if (valEq(kv.first, idx)) {
                            kv.second = std::move(v);
                            return;
                        }
                    cont.map->emplace_back(std::move(idx), std::move(v));
                    return;
                case VK::Counter:
                    for (auto& kv : *cont.map)
                        if (valEq(kv.first, idx)) {
                            kv.second = std::move(v);
                            return;
                        }
                    cont.map->push_back({std::move(idx), std::move(v)});
                    return;
                case VK::Deque:
                    (*cont.vec)[normIndex((int64_t)cont.vec->size(), idx.i)] =
                        std::move(v);
                    return;
                default:
                    panicHere("unsupported index assignment");
            }
        }

        case ast::ExKind::Slice: {
            if (!target.lhs) panicHere("invalid slice assignment target");
            if (target.elems.size() > 2 && target.elems[2]) {
                Value step = eval(*target.elems[2], env);
                if (step.i != 1) panicHere("slice assignment requires step 1");
            }
            if (v.k != VK::List)
                panicHere("slice assignment requires a list value");

            Value* base = lvaluePtr(*target.lhs, env);
            if (!base) panicHere("slice assignment target is not mutable");
            if (base->k == VK::Weak) *base = lockHeap(*base);
            if (base->k != VK::List)
                panicHere("slice assignment requires a list target");

            const int64_t len = static_cast<int64_t>(base->vec->size());
            int64_t lo = 0;
            int64_t hi = len;
            if (!target.elems.empty() && target.elems[0])
                lo = eval(*target.elems[0], env).i;
            if (target.elems.size() > 1 && target.elems[1])
                hi = eval(*target.elems[1], env).i;
            if (lo < 0) lo += len;
            if (hi < 0) hi += len;
            lo = std::clamp<int64_t>(lo, 0, len);
            hi = std::clamp<int64_t>(hi, 0, len);
            if (hi < lo) hi = lo;
            auto first = base->vec->begin() + lo;
            auto last = base->vec->begin() + hi;
            std::vector<Value> replacement = *v.vec;
            base->vec->erase(first, last);
            base->vec->insert(base->vec->begin() + lo, replacement.begin(),
                              replacement.end());
            return;
        }

        case ast::ExKind::Member: {
            // resolve the BASE as an lvalue so mutations land in the stored
            // struct/heap object itself (value semantics preserved)
            if (Value* ref = lvaluePtr(*target.lhs, env)) {
                if (target.nilSafe && ref->isNone()) return;
                memberWrite(*ref, target.text, std::move(v),
                            target.span.line, target.span.col);
                return;
            }
            Value base = eval(*target.lhs, env);
            if (base.k == VK::Weak) base = lockHeap(base);
            if (target.nilSafe && base.isNone()) return;
            memberWrite(base, target.text, std::move(v), target.span.line,
                        target.span.col);
            return;
        }

        default:
            panicHere("invalid assignment target");
    }
}

Deferred Interpreter::prepareDeferred(const Expr& callExpr, Env env) {
    Deferred d;
    if (callExpr.kind != ast::ExKind::Call)
        panicHere("defer expects a call expression");
    for (const auto& a : callExpr.args)
        d.args.push_back(eval(*a.value, env));

    const Expr& ce = *callExpr.lhs;
    if (ce.kind == ast::ExKind::Member) {
        Value recv = eval(*ce.lhs, env);
        d.callee = memberRead(recv, ce.text, ce.span.line, ce.span.col);
    } else if (ce.kind == ast::ExKind::Ident) {
        const std::string& nm = ce.text;
        if (const Value* v = env->find(nm)) {
            d.callee = *v;
        } else {
            auto fi = funcs_.find(nm);
            if (fi == funcs_.end())
                panicHere("undefined function '" + nm + "' in defer");
            d.callee.k = VK::Fn;
            d.callee.fn = fi->second;
            d.callee.env = globals_;
        }
    } else {
        d.callee = eval(ce, env);
    }
    return d;
}

// ---------------------------------------------------------------------------
// formatting
// ---------------------------------------------------------------------------

std::string Interpreter::applySpec(const std::string& text,
                                   const std::string& spec) {
    if (spec.empty()) return text;
    char fill = ' ';
    char align = 0;
    size_t i = 0;
    if (spec.size() > i + 1 && strchr("<^>", spec[i + 1])) {
        fill = spec[i];
        align = spec[i + 1];
        i += 2;
    } else if (i < spec.size() && strchr("<^>", spec[i])) {
        align = spec[i];
        ++i;
    }
    std::string wnum;
    while (i < spec.size() && isdigit((unsigned char)spec[i]))
        wnum += spec[i++];
    int width = wnum.empty() ? 0 : atoi(wnum.c_str());
    (void)i;
    if ((int)text.size() >= width) return text;
    int pad = width - (int)text.size();
    switch (align) {
        case '<': return text + std::string(pad, fill);
        case '>': return std::string(pad, fill) + text;
        case '^': {
            int left = pad / 2;
            return std::string(left, fill) + text +
                   std::string(pad - left, fill);
        }
        default:
            return text + std::string(pad, fill);
    }
}

Value Interpreter::formatFString(const Expr& e, Env env) {
    std::string out;
    for (const auto& part : e.parts) {
        if (!part.isExpr) {
            out += decodeEscapes(part.text);
            continue;
        }
        Value v = eval(*part.expr, env);
        out += applySpec(toStr(v), part.spec);
    }
    return Value::str(out);
}

Value Interpreter::sortList(Value listVal,
                            const std::vector<ast::CallArg>& args, Env env) {
    Value keyFn = Value::none();
    bool rev = false;
    for (const auto& a : args) {
        if (a.name == "key") keyFn = eval(*a.value, env);
        else if (a.name == "reverse") rev = truthy(eval(*a.value, env));
        else if (a.name.empty()) keyFn = eval(*a.value, env);
    }
    std::stable_sort(listVal.vec->begin(), listVal.vec->end(),
                     [&](const Value& x, const Value& y) {
                         Value kx = keyFn.k == VK::None
                                        ? x
                                        : callValue(keyFn, {x}, 0, 0);
                         Value ky = keyFn.k == VK::None
                                        ? y
                                        : callValue(keyFn, {y}, 0, 0);
                         return valLess(kx, ky);
                     });
    if (rev) std::reverse(listVal.vec->begin(), listVal.vec->end());
    return listVal;
}

// ---------------------------------------------------------------------------
// concurrency
// ---------------------------------------------------------------------------

Value Interpreter::spawnCall(const Expr& callExpr, Env env) {
    const Expr* c = &callExpr;
    while (c->kind == ast::ExKind::Try) c = c->lhs.get();

    Value callee;
    std::vector<Value> args;
    std::vector<std::pair<std::string, Value>> named;

    auto resolveCallee = [&](const Expr& ce) {
        if (ce.kind == ast::ExKind::Member) {
            Value recv = eval(*ce.lhs, env);
            callee = memberRead(recv, ce.text, ce.span.line, ce.span.col);
        } else if (ce.kind == ast::ExKind::Ident) {
            const std::string& nm = ce.text;
            if (const Value* v = env->find(nm)) {
                callee = *v;
            } else {
                auto fi = funcs_.find(nm);
                if (fi == funcs_.end())
                    panicHere("undefined function '" + nm + "' in spawn");
                callee.k = VK::Fn;
                callee.fn = fi->second;
                callee.env = globals_;
            }
        } else {
            callee = eval(ce, env);
        }
    };

    if (c->kind == ast::ExKind::Call) {
        resolveCallee(*c->lhs);
        for (const auto& a : c->args) {
            if (a.name.empty()) args.push_back(eval(*a.value, env));
            else named.emplace_back(a.name, eval(*a.value, env));
        }
    } else {
        resolveCallee(*c);                  // `spawn helper` with no parens
    }

    if (!named.empty()) {
        std::vector<std::string> slots;
        if (callee.k == VK::Fn && callee.fn) {
            for (const auto& p : callee.fn->params) slots.push_back(p.name);
        } else if (callee.k == VK::Builtin) {
            slots = callee.biParams;
        }
        if (slots.empty())
            panicHere("named arguments unsupported for spawned callee");
        mapNamedIntoPos(slots, args, named);
    }

    return spawnTask(std::move(callee), std::move(args));
}

Value Interpreter::spawnTask(Value callee, std::vector<Value> args) {
    auto t = std::make_shared<ThreadImpl>();
    t->scheduled = true;
    {
        std::lock_guard<std::mutex> lk(threadsM_);
        threads_.push_back(t);
    }
    if (!callee.env) callee.env = globals_;
    callee.env = snapshotEnv(callee.env);
    taskScheduler_->enqueue([this, callee, args, t]() mutable {
        threadEntry(std::move(callee), std::move(args), t);
    });
    Value h;
    h.k = VK::ThreadH;
    h.thread = t;
    return h;
}

Value Interpreter::awaitTask(const Value& task) {
    auto t = task.thread;
    if (!t) return Value::none();
    // POWER_PLAN §2.3: an aborted, still-running task is not awaited. The OS
    // thread keeps running (there is no unwinding), but the handle behaves as
    // cancelled. If it already finished, fall through and return the result.
    {
        std::unique_lock<std::mutex> lk(t->m);
        if (!t->done && t->aborted.load()) return Value::none();
        while (!t->done) {
            if (t->aborted.load()) return Value::none();
            // A worker waiting on a child must help its local deque. Local
            // task submission is what gives the executor work-first locality,
            // but without this hand-off a small configured pool can have every
            // worker waiting on a child that is queued behind it.
            lk.unlock();
            if (TaskScheduler::helpCurrent()) {
                lk.lock();
                continue;
            }
            lk.lock();
            t->cv.wait(lk, [&] { return t->done || t->aborted.load(); });
        }
    }
    // Join the OS thread unless we are awaiting our own task.
    joinThreadOnce(t);
    // A raised error is catchable at the await site; a panic is not.
    bool raised = false;
    bool panicked = false;
    Value raiseValue;
    Value result;
    std::string panicMsg;
    {
        std::lock_guard<std::mutex> lk(t->m);
        raised = t->raised;
        panicked = t->panicked;
        raiseValue = t->raiseValue;
        result = t->result;
        panicMsg = t->panicMsg;
    }
    if (raised) throw SignalRaise{std::move(raiseValue)};
    if (panicked) panicHere(panicMsg);
    return result;
}

void Interpreter::threadEntry(Value callee, std::vector<Value> args,
                              std::shared_ptr<ThreadImpl> t) {
    Value ret = Value::none();
    bool panicked = false;
    bool raised = false;
    Value raiseValue;
    std::string msg;
    std::vector<std::string> frames;
    ThreadImpl* previousTask = g_currentTask;
    g_currentTask = t.get();
    try {
        // Invoke the callee directly. Going through `callValue` would re-enter
        // the async dispatch and spawn a nested task forever for `async fn`.
        if (callee.k == VK::Fn && callee.lam)
            ret = runLambda(callee.lam, std::move(args),
                            callee.env ? callee.env : globals_);
        else if (callee.k == VK::Fn && callee.fn)
            ret = runFunc(callee.fn, std::move(args), {},
                          callee.env ? callee.env : globals_);
        else
            ret = callValue(std::move(callee), std::move(args), 0, 0);
    } catch (const PanicSignal& p) {
        panicked = true;
        msg = p.msg;
        frames = p.frames;
    } catch (const SignalRaise& r) {
        // `raise` in a task is a value to be propagated, not a panic: capture
        // it and let awaitTask re-raise it in the awaiting context.
        raised = true;
        raiseValue = r.errResult;
    } catch (const SignalCancel&) {
        t->aborted = true;
    } catch (...) {
        panicked = true;
        msg = "unknown error in task";
    }
    if (t) {
        {
            std::lock_guard<std::mutex> lk(t->m);
            t->result = std::move(ret);
            t->panicked = panicked;
            t->panicMsg = msg;
            t->panicFrames = frames;
            t->raised = raised;
            t->raiseValue = raiseValue;
            t->done = true;
        }
        t->cv.notify_all();
        notifySelectWaiters();
        if (panicked) {
            std::string full = "panic in spawned thread: " + msg;
            for (const auto& f : frames) full += "\n  " + f;
            fputs((full + "\n").c_str(), stderr);
        }
    } else if (panicked) {
        std::string full = "panic in spawned thread: " + msg;
        for (const auto& f : frames) full += "\n  " + f;
        fputs((full + "\n").c_str(), stderr);
    }
    g_currentTask = previousTask;
}

Value Interpreter::selectExec(const Stmt& s, Env env) {
    struct Prepared {
        enum Kind { Recv, Timer, Task, Gate } kind = Kind::Gate;
        Value cachedChan;                      // Recv
        Value cached;                          // Timer/Task/Gate
        const ast::Stmt::SelArm* arm = nullptr;
        const Expr* guard = nullptr;
    };
    std::vector<Prepared> prepared;
    for (const auto& sa : s.selArms) {
        Prepared pr;
        pr.arm = &sa;
        pr.guard = sa.guard.get();
        const Expr* op = sa.chanOp.get();
        bool recvCall = op->kind == ast::ExKind::Call && op->lhs &&
                        op->lhs->kind == ast::ExKind::Member &&
                        op->lhs->text == "recv";
        if (recvCall) {
            pr.kind = Prepared::Recv;
            pr.cachedChan = eval(*op->lhs->lhs, env);
        } else if (op->kind == ast::ExKind::Unary && op->op == "await") {
            // POWER_PLAN §2.10: `case v = await expr` arms await async
            // sources. Evaluating an async fn call or spawnable expr yields
            // a Task/ThreadH; awaiting a Timer/sleep returns a Timer.
            Value cv = eval(*op->rhs, env);
            if (cv.k == VK::ThreadH) {
                pr.kind = Prepared::Task;
                pr.cached = cv;
            } else if (cv.k == VK::Timer) {
                pr.kind = Prepared::Timer;
                pr.cached = cv;
            } else if (cv.k == VK::Chan) {
                pr.kind = Prepared::Recv;
                pr.cachedChan = cv;
            } else {
                // Try to await anyway; if it's a task handle stored indirectly
                pr.kind = Prepared::Task;
                pr.cached = cv;
            }
        } else {
            Value cv = eval(*op, env);
            if (cv.k == VK::Chan) {
                pr.kind = Prepared::Recv;
                pr.cachedChan = cv;
            } else if (cv.k == VK::Timer) {
                pr.kind = Prepared::Timer;
                pr.cached = cv;
            } else if (cv.k == VK::ThreadH) {
                // POWER_PLAN §2.10: a task handle is a source. The arm is ready
                // once the task finished; the bound name receives its result.
                pr.kind = Prepared::Task;
                pr.cached = cv;
            } else {
                pr.kind = Prepared::Gate;
                pr.cached = cv;
            }
        }
        prepared.push_back(std::move(pr));
    }

    const size_t n = prepared.size();
    // Unbiased selects rotate their starting arm so a permanently-ready arm
    // cannot starve the rest; `select biased` pins the source order. (Tokio
    // randomizes instead, but a rotation is deterministic and testable.)
    const size_t start =
        (n > 0 && !s.selBiased) ? (selectTurn_++) % n : 0;

    for (;;) {
        // M9: snapshot readiness before scanning (see SelectBus). A send that
        // races with this scan either fills the queue (seen below) or bumps the
        // generation (so the wait after the scan does not sleep through it).
        uint64_t seen;
        {
            SelectBus& bus = selectBus();
            std::lock_guard<std::mutex> lk(bus.m);
            seen = bus.gen;
        }
        bool hasGate = false;
        int64_t nextTimer = INT64_MAX;
        std::vector<bool> enabled(n, true);
        for (size_t k = 0; k < n; ++k) {
            const size_t idx = (start + k) % n;
            auto& pr = prepared[idx];
            if (pr.guard) {
                // A false guard must not consume a channel value or task.
                hasGate = true;
                if (!truthy(eval(*pr.guard, env))) {
                    enabled[idx] = false;
                    continue;
                }
            }
            bool ready = false;
            Value payload;
            switch (pr.kind) {
                case Prepared::Recv: {
                    auto slot = pr.cachedChan.chan->tryRecv();
                    if (slot.got) {
                        ready = true;
                        payload = slot.v;
                    } else if (slot.closed) {
                        // A closed, drained channel is permanently ready (Go's
                        // receive-from-closed case); bind `none` so the select
                        // cannot hang or spin on it.
                        ready = true;
                        payload = Value::none();
                    }
                    break;
                }
                case Prepared::Timer:
                    if (pr.cached.deadlineMs < nextTimer)
                        nextTimer = pr.cached.deadlineMs;
                    ready = nowMs() >= pr.cached.deadlineMs;
                    break;
                case Prepared::Task: {
                    auto t = pr.cached.thread;
                    if (t) {
                        std::lock_guard<std::mutex> lk(t->m);
                        ready = t->done || t->aborted;
                    } else {
                        ready = true;
                    }
                    // Join and read the result (or re-raise the task's error)
                    // only once it is done, so the select does not block here.
                    if (ready) payload = awaitTask(pr.cached);
                    break;
                }
                case Prepared::Gate:
                    hasGate = hasGate || selectGateCanChange(pr.cached);
                    ready = truthy(pr.cached);
                    if (ready) payload = pr.cached;
                    break;
            }
            if (!ready) continue;
            // POWER_PLAN §2.3: cancel the losing task arms. Their eager OS
            // threads still finish, but their handles become cancelled and a
            // later `await`/`join` returns `none` instead of blocking.
            for (size_t j = 0; j < n; ++j) {
                if (j == idx || !enabled[j]) continue;
                if (prepared[j].kind == Prepared::Task &&
                    prepared[j].cached.thread) {
                    prepared[j].cached.thread->aborted = true;
                    prepared[j].cached.thread->cv.notify_all();
                }
            }
            Env aenv = makeChild(env);
            if (!pr.arm->bind.empty())
                aenv->vars[pr.arm->bind] = payload;
            execBlock(pr.arm->body, aenv);
            return Value::none();
        }
        // POWER_PLAN §2.10: `else` is the non-blocking tail - taken when a
        // full pass found nothing ready.
        if (!s.elseBody.empty()) {
            execBlock(s.elseBody, makeChild(env));
            return Value::none();
        }
        // Mutable gates are woken by the interpreter statement-generation
        // pulse above. Everything else sleeps until a channel/task event or
        // the nearest timer deadline.
        if (hasGate) {
            SelectBus& bus = selectBus();
            std::unique_lock<std::mutex> lk(bus.m);
            bus.cv.wait(lk, [&] { return bus.gen != seen; });
            continue;
        }
        SelectBus& bus = selectBus();
        std::unique_lock<std::mutex> lk(bus.m);
        if (nextTimer == INT64_MAX) {
            bus.cv.wait(lk, [&] { return bus.gen != seen; });
        } else {
            int64_t now = nowMs();
            if (nextTimer <= now) continue;
            auto deadline =
                std::chrono::system_clock::now() +
                std::chrono::milliseconds(nextTimer - now);
            bus.cv.wait_until(lk, deadline,
                              [&] { return bus.gen != seen; });
        }
    }
}

void Interpreter::shutdownThreads() {
    std::vector<std::shared_ptr<ThreadImpl>> local;
    {
        std::lock_guard<std::mutex> lk(threadsM_);
        local.swap(threads_);
    }
    // Complete scheduled tasks before stopping their worker pool. A scheduled
    // task has no dedicated `std::thread`, so awaiting its condition is the
    // equivalent of joining it. Explicit `go` threads are joined below.
    for (auto& t : local) {
        if (!t || !t->scheduled) continue;
        std::unique_lock<std::mutex> lk(t->m);
        t->cv.wait(lk, [&] { return t->done; });
    }
    // Join (never detach) outstanding explicit threads. A detached thread outlives this
    // Interpreter and keeps touching globals_/env while they are destroyed,
    // which segfaulted intermittently when main exited with a live task
    // (`var h = spawn f;` and not awaiting it). threadEntry catches every
    // panic and never rethrows, so joining cannot abort the process; tasks
    // that never complete simply block here rather than crash.
    for (auto& t : local)
        if (t && t->th.joinable()) joinThreadOnce(t);
    // A completed task can retain its lexical environment through result or
    // raised values.  Drop those payloads before releasing the task handles so
    // task/channel tests do not leave an environment cycle behind.
    for (auto& t : local) {
        if (!t) continue;
        t->result = Value::none();
        t->raiseValue = Value::none();
        t->panicFrames.clear();
        t->panicMsg.clear();
    }
    if (taskScheduler_) taskScheduler_->shutdown();
}

// ---------------------------------------------------------------------------
// PLAN Phase 4: bytecode VM (core slice). Defined in this translation unit so
// it can reuse the anonymous-namespace helpers (normIndex, sliceOf,
// decodeCharText, lockHeap, typeTestMatches) and evaluate exactly like eval().
// ---------------------------------------------------------------------------

void Interpreter::enableVm() {
    if (vmEnabled_) return;
    if (!program_) panicHere("internal: enableVm without a program");
    if (!collected_) { collected_ = true; collectProgram(*program_); }
    const Stmt* mainFn = nullptr;
    auto it = funcs_.find("main");
    if (it != funcs_.end()) mainFn = it->second;

    std::unordered_set<std::string> uf;
    for (const auto& kv : funcs_) uf.insert(kv.first);
    std::unordered_set<std::string> bi = {
        "print","len","range","panic","catch_panic","printf","strlen",
        "assert","assert_eq","type","sum","typeof","offset_of",
        "drop",
        "any","all","sorted","reversed","enumerate","map","filter","reduce",
        "upper","lower","trim","contains","starts_with","ends_with","replace",
        "split","join",
        // Kirn-style CapCase free builtins (CapCase + __CapCase forms)
        "__Sqrt","Ord","__Ord","Chr","__Chr",
        "BitLength","__BitLength","BitCount","__BitCount",
        "Rational","__Rational","Numerator","__Numerator",
        "Denominator","__Denominator",
        "ToFloat","__ToFloat","ToInt","__ToInt","ToRational","__ToRational",
        "FAbs","__FAbs","__Abs",
        "Exp","__Exp","Log","__Log","Log2","__Log2","Log10","__Log10",
        "Sin","__Sin","Cos","__Cos","Tan","__Tan",
        "Sinh","__Sinh","Cosh","__Cosh","Tanh","__Tanh",
        "Floor","__Floor","Ceil","__Ceil","Round","__Round",
        "Trunc","__Trunc","Fract","__Fract",
        "IsNan","__IsNan","IsInfinite","__IsInfinite","IsFinite","__IsFinite",
        "BigInt","__BigInt","IsPrime","__IsPrime",
        "PowMod","__PowMod","ToBytes","__ToBytes","FromBytes","__FromBytes",
        "HexDigits","__HexDigits","ToString","__ToString",
        "RationalAdd","__RationalAdd","RationalSub","__RationalSub",
        "RationalMul","__RationalMul","RationalDiv","__RationalDiv",
        "RationalPow","__RationalPow","RationalEq","__RationalEq",
        "RationalNe","__RationalNe","RationalLt","__RationalLt",
        "RationalLe","__RationalLe","RationalGt","__RationalGt",
        "RationalGe","__RationalGe",
        "CopySign","__CopySign","Pow","__Pow",
        "Str","Int","Float","Bool","Min","Max",
        "sizeof","alignof",
    };
    std::unordered_set<std::string> mod = {
        "math","time","io","mem","json","text","os","bytes","sys","process","socket","crypto","compress","sqlite",
    };
    vmProg_ = std::make_unique<vm::CompileResult>(
        vm::compileProgram(program_->body, mainFn, uf, bi, mod));
    for (auto& function : vmProg_->prog.funcs) {
        auto targets = std::make_shared<std::vector<const Stmt*>>(function.code.size(), nullptr);
        for (size_t ip = 0; ip < function.code.size(); ++ip) {
            const auto& ins = function.code[ip];
            if (ins.op != vm::OP_CALL_NAME || ins.a < 0 ||
                static_cast<size_t>(ins.a) >= function.strConsts.size()) continue;
            auto found = funcs_.find(function.strConsts[static_cast<size_t>(ins.a)]);
            if (found != funcs_.end()) (*targets)[ip] = found->second;
        }
        function.callTargets = std::move(targets);
    }
    vmProfileEnabled_ = envGet("KIRN_VM_PROFILE") != nullptr;
    vmJitEnabled_ = envGet("KIRN_VM_JIT") != nullptr;
    vmNativeJitEnabled_ = envGet("KIRN_VM_JIT_NATIVE") != nullptr;
    if (const char* configured = envGet("KIRN_VM_HOT_THRESHOLD")) {
        char* end = nullptr;
        unsigned long long threshold = std::strtoull(configured, &end, 10);
        if (end != configured && *end == '\0' && threshold > 0)
            vmHotThreshold_ = static_cast<uint64_t>(threshold);
    }
    if (envGet("KIRN_VM_DUMP")) {
        for (size_t i = 0; i < vmProg_->prog.funcs.size(); ++i) {
            const vm::VmFunction& F = vmProg_->prog.funcs[i];
            std::cerr << "[vm fn " << i << "] '" << F.name << "' interp="
                      << F.interpreted << " ins=" << F.code.size() << "\n";
            for (const auto& I : F.code)
                std::cerr << "    " << (int)I.op << " a=" << I.a
                          << " b=" << I.b << " c=" << I.c << "\n";
        }
    }
    vmEnabled_ = true;
}

void Interpreter::dumpVmProfile() const {
    if (!vmProfileEnabled_) return;
    std::vector<std::pair<std::string, uint64_t>> counts;
    {
        std::lock_guard<std::mutex> lock(vmProfileM_);
        counts.reserve(vmCallCounts_.size());
        for (const auto& entry : vmCallCounts_) counts.push_back(entry);
    }
    std::sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    std::cerr << "vm profile threshold=" << vmHotThreshold_ << " functions="
              << counts.size() << "\n";
    for (const auto& [name, calls] : counts)
        std::cerr << "vm profile " << name << " calls=" << calls
                  << " hot=" << (calls >= vmHotThreshold_ ? "yes" : "no") << "\n";
    if (vmJitEnabled_)
        std::cerr << "vm jit quickened=" << vmQuickenedCode_.size() << "\n";
    if (vmNativeJitEnabled_)
        std::cerr << "vm jit native compiled=" << vmNativeJit_.size() << "\n";
}

const vm::VmFunction* Interpreter::vmFuncFor(const Stmt* fn) const {
    if (!vmEnabled_ || !vmProg_) return nullptr;
    auto it = vmProg_->defIdx.find(fn);
    if (it == vmProg_->defIdx.end()) return nullptr;
    if ((size_t)it->second >= vmProg_->prog.funcs.size()) return nullptr;
    const vm::VmFunction& vf = vmProg_->prog.funcs[(size_t)it->second];
    return vf.interpreted ? nullptr : &vf;
}

void Interpreter::enableNative() { nativeEnabled_ = true; }

void Interpreter::registerNative(const Stmt* fn, NativeBody body) {
    nativeFns_[fn] = std::move(body);
}

Value Interpreter::nativeEnvVar(const Env& e, const std::string& name) {
    if (const Value* v = e ? e->find(name) : nullptr) return *v;
    panicHere("native: unbound variable '" + name + "'");
}

Value Interpreter::nativeInvoke(Value callee, std::vector<Value> args) {
    return callValue(std::move(callee), std::move(args), 0, 0);
}

Value Interpreter::nativeInvokeMethod(Value obj, const std::string& name,
                                      std::vector<Value> args) {
    return invokeMethod(std::move(obj), name, std::move(args), {}, globals_, 0,
                        0, nullptr);
}

Value nativeInvokeMethod(Value obj, const std::string& name,
                         std::vector<Value> args) {
    if (!g_nativeInterpreter)
        panicHere("native trait dispatch outside an interpreter invocation");
    return g_nativeInterpreter->nativeInvokeMethod(std::move(obj), name,
                                                   std::move(args));
}

bool nativeValueEqual(const Value& a, const Value& b) {
    return valEq(a, b);
}

Value Interpreter::nativeWrapFunction(BuiltinFn fn) {
    Value x;
    x.k = VK::Builtin;
    x.bi = std::move(fn);
    return x;
}

const Interpreter::NativeBody* Interpreter::nativeFuncFor(const Stmt* fn) const {
    if (!nativeEnabled_) return nullptr;
    auto it = nativeFns_.find(fn);
    return it != nativeFns_.end() ? &it->second : nullptr;
}

Value Interpreter::nativeRunBody(const NativeBody& nb, Env fenv,
                                 const Stmt* fn) {
    Interpreter* previous = g_nativeInterpreter;
    g_nativeInterpreter = this;
    Value r;
    try {
        r = nb(fenv);
    } catch (...) {
        g_nativeInterpreter = previous;
        throw;
    }
    g_nativeInterpreter = previous;
    if (isResultRet(*fn))
        return r.k == VK::Result ? std::move(r) : Value::resultOk(std::move(r));
    return r;
}

Value Interpreter::makeEnumVPos(const std::string& enumName,
                                const std::string& variant,
                                std::vector<Value> pos, Env env) {
    (void)env;
    auto ei = enums_.find(enumName);
    if (ei == enums_.end()) panicHere("unknown enum '" + enumName + "'");
    const ast::Variant* vd = nullptr;
    for (const auto& var : ei->second->variants)
        if (var.name == variant) { vd = &var; break; }
    if (!vd)
        panicHere("enum '" + enumName + "' has no variant '" + variant + "'");
    Value v = Value::enumV(enumName, variant);
    size_t pi = 0;
    for (const auto& pd : vd->payload) {
        if (pi < pos.size()) v.payload.push_back(std::move(pos[pi++]));
        else
            panicHere("missing payload '" + pd.name + "' for " + enumName + "." +
                      variant);
    }
    return v;
}

Value Interpreter::vmRunBody(const vm::VmFunction& vf, Env fenv) {
    constexpr size_t kMaxCallDepth = 512;
    if (g_callDepth >= kMaxCallDepth)
        panicHere("call stack exhausted (maximum user call depth is 512)");
    ++g_callDepth;
    struct VmDepthGuard {
        ~VmDepthGuard() { --g_callDepth; }
    } depthGuard;

#ifndef _WIN32
    if (vmNativeJitEnabled_) {
        std::shared_ptr<VmNativeJitEntry> native;
        {
            std::lock_guard<std::mutex> lock(vmProfileM_);
            auto it = vmNativeJit_.find(&vf);
            if (it != vmNativeJit_.end()) native = it->second;
        }
        if (native && native->fn && vf.paramNames.size() == 1) {
            const Value* arg = fenv ? fenv->find(vf.paramNames[0]) : nullptr;
            if (arg && arg->k == VK::Int) {
                bool ok = false;
                int64_t result = native->fn(arg->i, &ok);
                if (ok) return Value::integer(result);
            }
        }
    }
#endif
    std::shared_ptr<const std::vector<vm::Ins>> quickened =
        std::atomic_load(&vf.quickenedCode);
    if (vmProfileEnabled_ || vmJitEnabled_ || vmNativeJitEnabled_) {
        if (vmProfileEnabled_ || !quickened) {
            std::lock_guard<std::mutex> lock(vmProfileM_);
            const uint64_t calls = ++vmCallCounts_[vf.name];
            if (vmJitEnabled_ && !quickened && calls >= vmHotThreshold_) {
                auto code = std::make_shared<std::vector<vm::Ins>>(vf.code);
                for (auto& ins : *code) {
                    if (ins.op != vm::OP_BINARY || ins.a < 0 ||
                        static_cast<size_t>(ins.a) >= vf.strConsts.size()) continue;
                    const std::string& op = vf.strConsts[static_cast<size_t>(ins.a)];
                    if (op == "+") ins.op = vm::OP_BINARY_ADD;
                    else if (op == "-") ins.op = vm::OP_BINARY_SUB;
                    else if (op == "*") ins.op = vm::OP_BINARY_MUL;
                    else if (op == "/") ins.op = vm::OP_BINARY_DIV;
                    else if (op == "%" || op == "mod") ins.op = vm::OP_BINARY_MOD;
                    else if (op == "**" || op == "pow") ins.op = vm::OP_BINARY_POW;
                    else if (op == "<") ins.op = vm::OP_LT;
                    else if (op == "<=") ins.op = vm::OP_LE;
                    else if (op == ">") ins.op = vm::OP_GT;
                    else if (op == ">=") ins.op = vm::OP_GE;
                    else if (op == "==") ins.op = vm::OP_EQ;
                    else if (op == "!=") ins.op = vm::OP_NE;
                }
                quickened = code;
                std::atomic_store(&vf.quickenedCode, quickened);
                vmQuickenedCode_[&vf] = std::move(code);
            }
#ifndef _WIN32
            if (vmNativeJitEnabled_ && vmNativeJit_.find(&vf) == vmNativeJit_.end() &&
                calls >= vmHotThreshold_) {
                if (auto native = compileVmNativeJit(vf)) vmNativeJit_[&vf] = std::move(native);
            }
#endif
        }
    }
    const auto& code = quickened ? *quickened : vf.code;
    const auto& SCC = vf.strConsts;
    const auto& K = vf.constants;

    // Compact 16-byte VM operand. Hot-path values (None/Bool/Int/Float/Char) are
    // stored inline; every other kind is boxed on the heap as a full `Value`.
    // This removes the ~472-byte Value copies that dominated the operand stack.
    struct VmVal {
        VK k = VK::None;
        union { bool b; int64_t i; double d; char32_t ch; Value* box; } u{};
        VmVal() {}
        VmVal(const VmVal& o) : k(o.k) {
            if (k == VK::None) { /* nothing */ }
            else if (k == VK::Bool) u.b = o.u.b;
            else if (k == VK::Int) u.i = o.u.i;
            else if (k == VK::Float) u.d = o.u.d;
            else if (k == VK::Char) u.ch = o.u.ch;
            else u.box = new Value(*o.u.box);
        }
        VmVal(VmVal&& o) noexcept : k(o.k) {
            if (k == VK::None) { /* nothing */ }
            else if (k == VK::Bool) u.b = o.u.b;
            else if (k == VK::Int) u.i = o.u.i;
            else if (k == VK::Float) u.d = o.u.d;
            else if (k == VK::Char) u.ch = o.u.ch;
            else u.box = o.u.box;
            o.k = VK::None;
        }
        VmVal& operator=(const VmVal& o) {
            if (this == &o) return *this;
            if (k != VK::None && k != VK::Bool && k != VK::Int &&
                k != VK::Float && k != VK::Char) delete u.box;
            k = o.k;
            if (k == VK::None) { /* nothing */ }
            else if (k == VK::Bool) u.b = o.u.b;
            else if (k == VK::Int) u.i = o.u.i;
            else if (k == VK::Float) u.d = o.u.d;
            else if (k == VK::Char) u.ch = o.u.ch;
            else u.box = new Value(*o.u.box);
            return *this;
        }
        VmVal& operator=(VmVal&& o) noexcept {
            if (this == &o) return *this;
            if (k != VK::None && k != VK::Bool && k != VK::Int &&
                k != VK::Float && k != VK::Char) delete u.box;
            k = o.k;
            if (k == VK::None) { /* nothing */ }
            else if (k == VK::Bool) u.b = o.u.b;
            else if (k == VK::Int) u.i = o.u.i;
            else if (k == VK::Float) u.d = o.u.d;
            else if (k == VK::Char) u.ch = o.u.ch;
            else u.box = o.u.box;
            o.k = VK::None;
            return *this;
        }
        ~VmVal() {
            if (k != VK::None && k != VK::Bool && k != VK::Int &&
                k != VK::Float && k != VK::Char) delete u.box;
        }
        bool isScalar() const {
            return k == VK::None || k == VK::Bool || k == VK::Int ||
                   k == VK::Float || k == VK::Char;
        }
        Value take() {   // consume: return full Value, leave None
            if (k == VK::None) { return Value::none(); }
            if (k == VK::Bool) { Value v = Value::boolean(u.b); k = VK::None; return v; }
            if (k == VK::Int)  { Value v = Value::integer(u.i); k = VK::None; return v; }
            if (k == VK::Float){ Value v = Value::floating(u.d); k = VK::None; return v; }
            if (k == VK::Char) { Value v = Value::chr(u.ch);    k = VK::None; return v; }
            Value v = std::move(*u.box);
            k = VK::None;
            delete u.box;
            return v;
        }
    };
    auto mkScalar = [](VK kk, int64_t i, double d, bool b, char32_t ch) -> VmVal {
        VmVal v; v.k = kk;
        if (kk == VK::Bool) v.u.b = b; else if (kk == VK::Float) v.u.d = d;
        else if (kk == VK::Char) v.u.ch = ch; else v.u.i = i;
        return v;
    };
    auto mkBox = [](Value&& x) -> VmVal {   // box a non-scalar value
        VmVal v; v.k = x.k; v.u.box = new Value(std::move(x)); return v;
    };
    // Lift a full Value into a VmVal (inline if scalar, else box).
    auto fromVal = [&mkScalar, &mkBox](Value&& x) -> VmVal {
        switch (x.k) {
            case VK::None: return VmVal();
            case VK::Bool: return mkScalar(VK::Bool, 0, 0, x.b, 0);
            case VK::Int:  return mkScalar(VK::Int, x.i, 0, false, 0);
            case VK::Float:return mkScalar(VK::Float, 0, x.d, false, 0);
            case VK::Char: return mkScalar(VK::Char, 0, 0, false, x.ch);
            default:       return mkBox(std::move(x));
        }
    };

    // ---- Specialized numeric binary/unary fast paths (no string compare) ----
    // Opcode encodes the operator as an integer, so the hot arithmetic/comparison
    // loop dispatches on a small int instead of comparing operator strings. Each
    // fast path operates entirely on unboxed VmVal scalars and pushes a scalar
    // result; on any non-scalar operand it returns false so the caller falls back
    // to the exact tree-walker helper (binop / compareOne) via take().
    enum BinK : uint8_t {
        B_ADD, B_SUB, B_MUL, B_DIV, B_MOD, B_POW,
        B_LT, B_LE, B_GT, B_GE, B_EQ, B_NE
    };
    auto binFast = [](BinK k, const VmVal& l, const VmVal& r, VmVal& out) -> bool {
        if (l.k != VK::Int && l.k != VK::Float) return false;
        if (r.k != VK::Int && r.k != VK::Float) return false;
        switch (k) {
            case B_ADD: case B_SUB: case B_MUL: case B_DIV: case B_MOD: case B_POW: {
                if (l.k == VK::Float || r.k == VK::Float) {
                    double a = l.k == VK::Float ? l.u.d : (double)l.u.i;
                    double b = r.k == VK::Float ? r.u.d : (double)r.u.i;
                    double res;
                    if (k == B_ADD) res = a + b;
                    else if (k == B_SUB) res = a - b;
                    else if (k == B_MUL) res = a * b;
                    else if (k == B_DIV) res = a / b;
                    else if (k == B_MOD)
                        res = std::fmod(std::fmod(a, b) + b, b);
                    else res = std::pow(a, b);
                    out.k = VK::Float; out.u.d = res; return true;
                }
                int64_t a = l.u.i, b = r.u.i, res;
                if (k == B_ADD) res = checkedInt(i128(a) + i128(b));
                else if (k == B_SUB) res = checkedInt(i128(a) - i128(b));
                else if (k == B_MUL) res = checkedInt(i128(a) * i128(b));
                else if (k == B_DIV) {
                    if (b == 0) return false;
                    out.k = VK::Float; out.u.d = (double)a / (double)b; return true;
                }
                else if (k == B_MOD) {
                    if (b == 0) return false;
                    i128 m = i128(a) % i128(b);
                    if (m != i128(0) && ((a < 0) != (b < 0))) m += i128(b);
                    res = checkedInt(m);
                }
                else { out.k = VK::Float; out.u.d = std::pow((double)a, (double)b); return true; }
                out.k = VK::Int; out.u.i = res; return true;
            }
            default: { // comparisons
                bool res;
                if (l.k == VK::Float || r.k == VK::Float) {
                    double a = l.k == VK::Float ? l.u.d : (double)l.u.i;
                    double b = r.k == VK::Float ? r.u.d : (double)r.u.i;
                    if (k == B_LT) res = a < b; else if (k == B_LE) res = a <= b;
                    else if (k == B_GT) res = a > b; else if (k == B_GE) res = a >= b;
                    else if (k == B_EQ) res = a == b; else res = a != b;
                } else {
                    int64_t a = l.u.i, b = r.u.i;
                    if (k == B_LT) res = a < b; else if (k == B_LE) res = a <= b;
                    else if (k == B_GT) res = a > b; else if (k == B_GE) res = a >= b;
                    else if (k == B_EQ) res = a == b; else res = a != b;
                }
                out.k = VK::Bool; out.u.b = res; return true;
            }
        }
    };
    auto slowBin = [this, &fromVal](const char* op, VmVal l, VmVal r) -> VmVal {
        Value lv = l.take(); Value rv = r.take();
        std::string so(op);
        if (so == "<" || so == "<=" || so == ">" || so == ">=")
            return fromVal(compareOne(so, lv, rv));
        return fromVal(binop(so, lv, rv, 0, 0));
    };

    // Flat operand stack with an explicit stack pointer (index-SP). The vector
    // is pre-sized once so push/pop reuse slots via `st[sp]`/`st[sp-1]` instead
    // of issuing push_back/pop_back (with their size/capacity bookkeeping and
    // element destruction) per op. It still grows on the heap if ever overflowed,
    // so it is safe for deep recursion (no fixed call-stack buffer).
    std::vector<VmVal> st;
    size_t sp = 0;
    struct VmIter {
        enum Kind { Vec, Range } kind = Vec;
        std::shared_ptr<std::vector<Value>> vecRef; // Vec mode: backing vector
        size_t idx = 0;           // Vec mode: next read position
        int64_t cur = 0, end = 0, step = 1; // Range mode
    };
    std::vector<VmIter> iters;
    size_t pc = 0;
    Env env = fenv;
    st.reserve(1024);
    // Frame-level slot storage. Params are bound into fenv by runFunc before
    // entering here; preload them so OP_LOAD_LOCAL/OP_STORE_LOCAL hit locals[].
    std::vector<VmVal> locals;
    if (vf.useSlots) {
        locals.resize(vf.slotNames.size());
        for (size_t i = 0; i < vf.slotNames.size(); ++i) {
            auto it = fenv->vars.find(vf.slotNames[i]);
            if (it != fenv->vars.end()) locals[i] = fromVal(std::move(it->second));
        }
    }

    auto pop = [&]() -> VmVal {
        VmVal v = std::move(st[sp - 1]);
        --sp;
        return v;
    };
    auto push = [&](VmVal v) {
        if (sp < st.size()) st[sp] = std::move(v);
        else st.push_back(std::move(v));
        ++sp;
    };
    // Compiler emits relative offsets measured from the jump instruction's own
    // index (a = target - here()). The dispatch loop has already advanced `pc`
    // past it (code[pc++]), so subtract one to land exactly on the target.
    auto jmp = [&](int32_t off) { pc = (size_t)((int64_t)pc + (int64_t)off - 1); };

    while (pc < code.size()) {
        const Ins& ins = code[pc++];
        switch (ins.op) {
            case OP_NONEZ: push(VmVal()); break;
            case OP_TRUE: push(mkScalar(VK::Bool, 0, 0, true, 0)); break;
            case OP_FALSE: push(mkScalar(VK::Bool, 0, 0, false, 0)); break;
            case OP_BOOL: { VmVal v = pop(); Value fv = v.take(); push(fromVal(Value::boolean(truthyValue(fv)))); break; }
            case OP_PUSH_CONST_STR: push(fromVal(Value::str(SCC[(size_t)ins.a]))); break;
            case OP_INT: case OP_FLOAT: case OP_CHAR:
            case OP_STR: case OP_STR_RAW: case OP_STR_BYTES: case OP_STR_C:
                push(fromVal(Value(K[(size_t)ins.a]))); break;

            case OP_LOAD_LOCAL: push(locals[(size_t)ins.a]); break;

            case OP_LOAD: {
                const std::string& n = SCC[(size_t)ins.a];
                if (const Value* v = env->find(n)) { push(fromVal(Value(*v))); break; }
                auto fi = funcs_.find(n);
                if (fi != funcs_.end()) {
                    Value f; f.k = VK::Fn; f.fn = fi->second; f.env = globals_;
                    push(mkBox(std::move(f))); break;
                }
                if (structs_.count(n)) {
                    Value m; m.k = VK::Module; m.typeName = "__struct__:" + n;
                    push(mkBox(std::move(m))); break;
                }
                if (enums_.count(n)) {
                    Value m; m.k = VK::Module; m.typeName = "__enum__:" + n;
                    push(mkBox(std::move(m))); break;
                }
                panicHere("undefined variable '" + n + "'");
                break;
            }

            case OP_STORE: {
                const std::string& n = SCC[(size_t)ins.a];
                Value v = pop().take();
                if (Value* r = env->findRef(n)) *r = std::move(v);
                else env->vars[n] = std::move(v);
                break;
            }

            case OP_STORE_LOCAL: locals[(size_t)ins.a] = pop(); break;

            case OP_UNARY: {
                const std::string& op = SCC[(size_t)ins.a];
                VmVal v = pop();
                if (v.k == VK::Int || v.k == VK::Float) {
                    if (op == "-") { if (v.k==VK::Int) v.u.i=-v.u.i; else v.u.d=-v.u.d; push(v); break; }
                    if (op == "+") { push(v); break; }
                    if (op == "~" ) { if (v.k==VK::Int) { v.u.i = ~v.u.i; push(v); break; } }
                    if (op == "not") { push(fromVal(Value::boolean(v.k!=VK::Int ? (v.u.d!=0.0) : (v.u.i!=0)))); break; }
                } else if (op == "not") {
                    Value ft = pop().take();  // consume dv (was 'v'? v already popped) -> use truthy
                    push(fromVal(Value::boolean(!truthyValue(ft)))); break;
                }
                if (op == "-" || op == "+" || op == "~") panicHere("unary operator expects a number");
                if (op == "&" || op == "*") { push(v); break; }
                panicHere("unknown unary operator '" + op + "'");
                break;
            }

            case OP_UNARANGE: {
                VmVal lo = pop();
                VmVal r; r.k = VK::Range; r.u.box = new Value(Value::rangeV(lo.u.i, -1, false));
                push(r);
                break;
            }

            case OP_BINARY: {
                const std::string& op = SCC[(size_t)ins.a];
                VmVal r = pop();
                VmVal l = pop();
                if (op == ".." || op == "..=") {
                    push(fromVal(Value::rangeV(l.u.i, r.u.i, op == "..=")));
                    break;
                }
                push(slowBin(op.c_str(), l, r));
                break;
            }

            case OP_RANGE: {
                VmVal step = ins.b ? pop() : VmVal{};
                VmVal r = pop();
                VmVal l = pop();
                Value out = Value::rangeV(l.u.i, r.u.i, ins.a != 0);
                if (ins.b) out.step = step.u.i;
                if (out.step <= 0) panicHere("range step must be positive");
                push(fromVal(std::move(out)));
                break;
            }

            // Specialized arithmetic/comparison fast paths (no string compare).
            case OP_BINARY_ADD: case OP_BINARY_SUB: case OP_BINARY_MUL:
            case OP_BINARY_DIV: case OP_BINARY_MOD: case OP_BINARY_POW:
            case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_EQ: case OP_NE: {
                VmVal r = pop();
                VmVal l = pop();
                VmVal o;
                BinK k;
                const char* fb;
                switch (ins.op) {
                    case OP_BINARY_ADD: k = B_ADD; fb = "+"; break;
                    case OP_BINARY_SUB: k = B_SUB; fb = "-"; break;
                    case OP_BINARY_MUL: k = B_MUL; fb = "*"; break;
                    case OP_BINARY_DIV: k = B_DIV; fb = "/"; break;
                    case OP_BINARY_MOD: k = B_MOD; fb = "%"; break;
                    case OP_BINARY_POW: k = B_POW; fb = "**"; break;
                    case OP_LT: k = B_LT; fb = "<"; break;
                    case OP_LE: k = B_LE; fb = "<="; break;
                    case OP_GT: k = B_GT; fb = ">"; break;
                    case OP_GE: k = B_GE; fb = ">="; break;
                    case OP_EQ: k = B_EQ; fb = "=="; break;
                    default:   k = B_NE; fb = "!="; break;
                }
                if (binFast(k, l, r, o)) push(std::move(o));
                else push(slowBin(fb, l, r));
                break;
            }

            case OP_NEG: {
                VmVal v = pop();
                if (v.k == VK::Int) {
                    v.u.i = checkedInt(-i128(v.u.i));
                    push(std::move(v));
                    break;
                }
                if (v.k == VK::Float) { v.u.d = -v.u.d; push(std::move(v)); break; }
                panicHere("unary operator expects a number");
                break;
            }

            case OP_NOT: {
                VmVal v = pop();
                bool t;
                if (v.k == VK::None) t = false;
                else if (v.k == VK::Bool) t = v.u.b;
                else if (v.k == VK::Int) t = v.u.i != 0;
                else if (v.k == VK::Float) t = v.u.d != 0.0;
                else { Value fv = v.take(); t = truthyValue(fv); }
                push(mkScalar(VK::Bool, 0, 0, !t, 0));
                break;
            }

            case OP_IS: {
                VmVal l = pop();
                if (ins.a < 0) push(mkScalar(VK::Bool,0,0,l.k == VK::None,0));
                else { Value lv = l.take(); push(fromVal(Value::boolean(typeTestMatches(lv, SCC[(size_t)ins.a])))); }
                break;
            }

            case OP_IN: {
                Value rv = pop().take();
                Value lv = pop().take();
                switch (rv.k) {
                    case VK::List: case VK::Set: case VK::Tuple: {
                        bool found = false;
                        for (const auto& el : *rv.vec)
                            if (valuesEqual(lv, el)) { found = true; break; }
                        push(fromVal(Value::boolean(found)));
                        break;
                    }
                    case VK::Dict: {
                        bool found = false;
                        for (const auto& kv : *rv.map)
                            if (valuesEqual(lv, kv.first)) { found = true; break; }
                        push(fromVal(Value::boolean(found)));
                        break;
                    }
                    case VK::Str: {
                        if (lv.k != VK::Str)
                            panicHere("'in' on strings needs a string needle");
                        push(fromVal(Value::boolean(
                            rv.s.find(lv.s) != std::string::npos)));
                        break;
                    }
                    case VK::Range:
                        push(fromVal(Value::boolean(rv.step > 0 &&
                            lv.i >= rv.lo &&
                            (rv.inclusive ? lv.i <= rv.hi : lv.i < rv.hi) &&
                            ((lv.i - rv.lo) % rv.step == 0))));
                        break;
                    default:
                        panicHere("'in' unsupported operand");
                }
                break;
            }

            case OP_MAKE_LIST: case OP_MAKE_SET: case OP_MAKE_TUPLE: {
                std::vector<Value> vs((size_t)ins.a);
                for (int32_t i = ins.a - 1; i >= 0; --i) vs[(size_t)i] = pop().take();
                if (ins.op == OP_MAKE_LIST) push(fromVal(Value::list(std::move(vs))));
                else if (ins.op == OP_MAKE_SET) push(fromVal(makeSet(std::move(vs))));
                else push(fromVal(Value::tuple(std::move(vs))));
                break;
            }

            case OP_MAKE_DICT: {
                Value d = Value::dict();
                // Stack holds k1 v1 k2 v2 ... so pop reverses; replay in
                // original order so last-wins matches the tree-walker.
                std::vector<std::pair<Value, Value>> items;
                items.reserve((size_t)ins.a);
                for (int32_t i = 0; i < ins.a; ++i) {
                    Value val = pop().take();
                    Value key = pop().take();
                    items.emplace_back(std::move(key), std::move(val));
                }
                for (auto it = items.rbegin(); it != items.rend(); ++it)
                    dictPutInPlace(d, std::move(it->first), std::move(it->second));
                push(fromVal(std::move(d)));
                break;
            }

            case OP_APPEND: {
                // Comprehensions grow a collection inside a loop. a selects the
                // target kind: 0=list, 1=set, 2=dict. Stack is [cont, item] for
                // list/set or [cont, key, val] for dict; pop the item(s) and the
                // container, mutate in place, push the container back.
                if (ins.a == 2) {
                    Value val = pop().take();
                    Value key = pop().take();
                    Value cont = pop().take();
                    if (cont.k == VK::Dict) dictPutInPlace(cont, std::move(key), std::move(val));
                    push(fromVal(std::move(cont)));
                } else {
                    Value item = pop().take();
                    Value cont = pop().take();
                    if (ins.a == 1) {
                        if (cont.k == VK::Set) {
                            bool dup = false;
                            for (auto& e : *cont.vec)
                                if (valEq(e, item)) { dup = true; break; }
                            if (!dup) cont.vec->push_back(std::move(item));
                        }
                    } else if (cont.k == VK::List) {
                        cont.vec->push_back(std::move(item));
                    }
                    push(fromVal(std::move(cont)));
                }
                break;
            }

            case OP_INDEX: {
                Value idx = pop().take();
                Value obj = pop().take();
                if (obj.k == VK::Weak) obj = lockHeap(obj);
                switch (obj.k) {
                    case VK::List: case VK::Tuple:
                        push(fromVal(Value((*obj.vec)[normIndex((int64_t)obj.vec->size(), idx.i)])));
                        break;
                    case VK::Dict: {
                        bool hit = false; Value rv;
                        for (const auto& kv : *obj.map)
                            if (valuesEqual(kv.first, idx)) { rv = kv.second; hit = true; break; }
                        if (!hit) panicHere("dict key not found");
                        push(fromVal(std::move(rv)));
                        break;
                    }
                    case VK::Str: case VK::Bytes: {
                        size_t n = normIndex((int64_t)obj.s.size(), idx.i);
                        if (obj.k == VK::Bytes)
                            push(fromVal(Value::integer((unsigned char)obj.s[n])));
                        else
                            push(fromVal(Value::chr(decodeCharText(obj.s.substr(n, 1)))));
                        break;
                    }
                    case VK::ByteArray: case VK::View: {
                        std::string d = bytesData(obj);
                        size_t n = normIndex((int64_t)d.size(), idx.i);
                        push(fromVal(Value::integer((unsigned char)d[n])));
                        break;
                    }
                    case VK::Deque: {
                        push(fromVal(Value((*obj.vec)[normIndex((int64_t)obj.vec->size(), idx.i)])));
                        break;
                    }
                    case VK::Counter: {
                        Value rv = Value::integer(0);
                        for (const auto& kv : *obj.map)
                            if (valuesEqual(kv.first, idx)) { rv = kv.second; break; }
                        push(fromVal(std::move(rv)));
                        break;
                    }
                    default:
                        if (obj.k == VK::Struct || obj.k == VK::Heap)
                            push(fromVal(invokeMethod(obj, "index", {idx}, {}, env, 0, 0, nullptr)));
                        else
                            panicHere("value is not indexable");
                        break;
                }
                break;
            }

            case OP_SLICE: {
                Value hi = pop().take();
                Value lo = pop().take();
                Value obj = pop().take();
                if (obj.k == VK::Weak) obj = lockHeap(obj);
                push(fromVal(sliceOf(obj, lo.i, hi.i, ins.a != 0, 1)));
                break;
            }
            case OP_SLICE3: {
                Value step = pop().take();
                Value hi = pop().take();
                Value lo = pop().take();
                Value obj = pop().take();
                if (obj.k == VK::Weak) obj = lockHeap(obj);
                push(fromVal(sliceOf(obj, lo.i, hi.i, false, step.i)));
                break;
            }

            case OP_MEMBER: {
                const std::string& name = SCC[(size_t)ins.a];
                Value recv = pop().take();
                if (recv.k == VK::Weak) recv = lockHeap(recv);
                if (recv.isNone() && ins.b) { push(VmVal()); break; }
                if (recv.k == VK::Module &&
                    recv.typeName.rfind("__enum__:", 0) == 0) {
                    push(fromVal(makeEnumVPos(recv.typeName.substr(9), name, {}, env)));
                    break;
                }
                push(fromVal(memberRead(recv, name, 0, 0)));
                break;
            }

            case OP_MEMBER_METHOD: {
                const std::string& name = SCC[(size_t)ins.a];
                std::vector<Value> args((size_t)ins.b);
                for (int32_t i = ins.b - 1; i >= 0; --i) args[(size_t)i] = pop().take();
                Value recv = pop().take();
                if (recv.k == VK::Weak) recv = lockHeap(recv);
                if (recv.isNone() && ins.c) { push(VmVal()); break; }
                if (recv.k == VK::Module &&
                    recv.typeName.rfind("__enum__:", 0) == 0) {
                    push(fromVal(makeEnumVPos(recv.typeName.substr(9), name,
                                       std::move(args), env)));
                    break;
                }
                push(fromVal(invokeMethod(std::move(recv), name, std::move(args), {},
                                   env, 0, 0, nullptr)));
                break;
            }

            case OP_CALL_NAME: {
                const std::string& n = SCC[(size_t)ins.a];
                std::vector<Value> args((size_t)ins.b);
                for (int32_t i = ins.b - 1; i >= 0; --i) args[(size_t)i] = pop().take();
                Value callee;
                if (const Value* v = env->find(n)) callee = *v;
                else if (vf.callTargets && (pc - 1) < vf.callTargets->size() &&
                         (*vf.callTargets)[pc - 1]) {
                    callee.k = VK::Fn;
                    callee.fn = (*vf.callTargets)[pc - 1];
                    callee.env = globals_;
                } else if (funcs_.count(n)) {
                    callee.k = VK::Fn;
                    callee.fn = funcs_[n];
                    callee.env = globals_;
                } else {
                    panicHere("undefined function '" + n + "'");
                }
                push(fromVal(callValue(std::move(callee), std::move(args), 0, 0)));
                break;
            }

            case OP_CALL: {
                std::vector<Value> args((size_t)ins.a);
                for (int32_t i = ins.a - 1; i >= 0; --i) args[(size_t)i] = pop().take();
                Value callee = pop().take();
                push(fromVal(callValue(std::move(callee), std::move(args), 0, 0)));
                break;
            }

            case OP_TRY: {
                VmVal v = pop();
                if (v.k == VK::Result) {
                    Value fv = v.take();
                    if (fv.variant == "err") throw SignalRaise{std::move(fv)};
                    push(fromVal(Value(fv.payload[0])));
                } else push(std::move(v));
                break;
            }

            case OP_JUMP: jmp(ins.a); break;
            case OP_JUMP_IF_FALSE: {
                VmVal c = pop();
                bool t;
                if (c.k == VK::None) t = false;
                else if (c.k == VK::Bool) t = c.u.b;
                else if (c.k == VK::Int) t = c.u.i != 0;
                else if (c.k == VK::Float) t = c.u.d != 0.0;
                else { Value fv = c.take(); t = truthyValue(fv); }
                if (!t) jmp(ins.a);
                break;
            }
            case OP_JUMP_IF_TRUE: {
                VmVal c = pop();
                bool t;
                if (c.k == VK::None) t = false;
                else if (c.k == VK::Bool) t = c.u.b;
                else if (c.k == VK::Int) t = c.u.i != 0;
                else if (c.k == VK::Float) t = c.u.d != 0.0;
                else { Value fv = c.take(); t = truthyValue(fv); }
                if (t) jmp(ins.a);
                break;
            }

            case OP_SCOPE_ENTER: env = makeChild(env); break;
            case OP_SCOPE_LEAVE: env = env->parent; break;

            case OP_DEFINE: {
                // A declaration always creates a NEW binding in the current
                // frame. It must not use OP_STORE's findRef, which walks to the
                // nearest enclosing binding: that turns `var x = 2` inside a
                // block into an assignment to the outer x, so the block-local
                // declaration escapes the block. The tree-walker draws the same
                // line in bindDecl ("a declaration ALWAYS creates a new binding
                // in the current frame (shadowing) ... mirrors the checker").
                const std::string& n = SCC[(size_t)ins.a];
                env->vars[n] = pop().take();
                break;
            }

            case OP_EXPR: pop(); break;

            case OP_ITER_BEGIN: {
                Value seq = pop().take();
                VmIter it;
                if (seq.k == VK::Range) {
                    // Stream ranges (like the tree-walker) instead of
                    // materialising: for `0..n` this avoids a giant Vector.
                    int64_t h = seq.hi < 0 ? 9007199254740992LL : seq.hi;
                    it.kind = VmIter::Range;
                    it.cur = seq.lo;
                    it.end = seq.inclusive ? h + 1 : h;
                    it.step = seq.step;
                    iters.push_back(std::move(it));
                    break;
                }
                std::shared_ptr<std::vector<Value>> items;
                switch (seq.k) {
                    case VK::None:
                        items = std::make_shared<std::vector<Value>>();
                        break;
                    case VK::List: case VK::Set: case VK::Tuple: case VK::Gen:
                    case VK::Deque:
                        items = seq.vec;
                        break;
                    case VK::Dict: {
                        items = std::make_shared<std::vector<Value>>();
                        for (const auto& kv : *seq.map) items->push_back(kv.first);
                        break;
                    }
                    case VK::Str:
                        items = std::make_shared<std::vector<Value>>();
                        for (char c : seq.s)
                            items->push_back(Value::chr((char32_t)(unsigned char)c));
                        break;
                    case VK::Bytes:
                        items = std::make_shared<std::vector<Value>>();
                        for (char c : seq.s)
                            items->push_back(Value::integer((int64_t)(unsigned char)c));
                        break;
                    case VK::Counter:
                        items = std::make_shared<std::vector<Value>>();
                        for (const auto& kv : *seq.map)
                            if (kv.second.i != 0) items->push_back(kv.first);
                        break;
                    case VK::Chan: {
                        items = std::make_shared<std::vector<Value>>();
                        for (;;) {
                            auto s = seq.chan->recv();
                            if (!s.got) break;
                            items->push_back(std::move(s.v));
                        }
                        break;
                    }
                    case VK::Struct: case VK::Heap: {
                        items = std::make_shared<std::vector<Value>>();
                        Value selfCopy = seq;
                        if (hasStructMethod(selfCopy, "iter"))
                            selfCopy = invokeMethod(selfCopy, "iter", {}, {}, env,
                                                    0, 0, nullptr);
                        for (;;) {
                            Value nv = invokeMethod(selfCopy, "next", {}, {}, env,
                                                    0, 0, &selfCopy);
                            if (nv.isNone()) break;
                            items->push_back(nv);
                        }
                        break;
                    }
                    default:
                        panicHere("value is not iterable");
                }
                it.kind = VmIter::Vec;
                it.vecRef = std::move(items);
                it.idx = 0;
                iters.push_back(std::move(it));
                break;
            }

            case OP_ITER_NEXT: {
                auto& it = iters.back();
                if (it.kind == VmIter::Range) {
                    if (it.step <= 0) panicHere("range step must be positive");
                    if (it.cur < it.end) {
                        push(mkScalar(VK::Int, it.cur, 0, false, 0)); // value first
                        it.cur += it.step;
                        push(mkScalar(VK::Bool,0,0,true,0));            // hasNext on top
                    } else {
                        push(mkScalar(VK::Bool,0,0,false,0));
                    }
                } else {
                    if (it.idx < it.vecRef->size()) {
                        push(fromVal(Value((*it.vecRef)[it.idx++])));
                        push(mkScalar(VK::Bool,0,0,true,0));
                    } else {
                        push(mkScalar(VK::Bool,0,0,false,0));
                    }
                }
                break;
            }

            case OP_ITER_VALUE_VAR: {
                const std::string& n = SCC[(size_t)ins.a];
                Value v = pop().take();
                env->vars[n] = std::move(v);
                break;
            }

            case OP_ITER_VALUE_LOCAL:
                locals[(size_t)ins.a] = pop();
                break;

            case OP_ITER_END: iters.pop_back(); break;

            case OP_RETURN: return pop().take();
            case OP_RETURN_NONE: return Value::none();

            case OP_HALT:
            default:
                panicHere("internal: unexpected VM opcode");
                break;
        }
    }
    return Value::none();
}

} // namespace interp
} // namespace kirn
