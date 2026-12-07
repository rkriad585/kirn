#pragma once
// Runtime value model for the Kirn tree-walking interpreter (plan §10.4).
//
// Copy semantics encode language semantics directly:
//   - Struct instances are copied by value on assignment (plan §6.1).
//   - List / Dict / Set are reference types (shared_ptr), matching the
//     aliasing behaviour exercised by examples 16 and 30.
//   - `new T(...)` produces a refcounted heap handle (VK::Heap); a field
//     declared `weak` stores VK::Weak so cycles can break (examples 27/28).
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ast/ast.h"

namespace kirn {
namespace interp {

struct Value;
struct EnvS;
using Env = std::shared_ptr<EnvS>;

// Runtime-owned container tracking lets the interpreter reclaim reference
// cycles such as `a = []; a.push(a)` at shutdown.  The normal shared_ptr model
// cannot reclaim those cycles by itself.
void trackValueVec(const std::shared_ptr<std::vector<Value>>& value);
void trackValueMap(
    const std::shared_ptr<std::vector<std::pair<Value, Value>>>& value);
void releaseValueContainerCycles();

struct ChanImpl;
struct HeapObj;
struct ThreadImpl;
struct SyncImpl;
struct GeneratorState;

struct FileImpl {
    std::string path;
    std::string mode;
    int64_t position = 0;
    bool closed = false;
};

struct SqliteImpl {
    void* db = nullptr;
    bool closed = false;
};

enum class VK {
    None, Bool, Int, Float, Rational, BigInt, Complex, Decimal, BigFloat, Str, Symbol, Bytes, ByteArray, View, Char,
    List, Dict, Set, Tuple, Range, Slice, Ellipsis, Deque, Counter,
    Struct,                                   // by-value instance
    Heap, Weak,                               // `new` handles
    EnumV,                                    // enum variant w/ payload
    Result,                                   // ok(v) / err(e)
    Fn,                                       // named function or lambda
    Builtin,                                  // builtin global fn / method impl
    Gen,                                      // generator (yield) — eager or lazy frame
    Chan, ThreadH, Timer, Module, File, Sqlite, Arena, Ptr,
    Mutex, RwMutex, WaitGroup, Once, Cond, Atomic, Barrier, Semaphore, FfiHandle,
};

using BuiltinFn = std::function<Value(std::vector<Value>&)>;

struct HeapObj {
    std::string typeName;
    std::vector<std::pair<std::string, Value>> fields;
    std::vector<std::string> weakFields;       // `weak var` slots hold VK::Weak
};

struct Value {
    VK k = VK::None;

    // scalars
    bool b = false;
    int64_t i = 0;
    double d = 0.0;
    char32_t ch = 0;
    std::string s;                            // Str/Symbol content / names below
    uint64_t symbolId = 0;                    // stable process-local intern identity
    // Declared type name on this binding (e.g. "i32"); empty if unknown.
    // Set at declaration (VarDecl/Local/Global/Const/temp) from declType and
    // carried on the Value so method dispatch can phrase width-sensitive
    // semantics (checked_*) off the declared type, not the Value's i64 body.
    std::string declTyName;
    // Rational fields (valid when k == VK::Rational)
    int64_t num = 0;                          // numerator (always normalized, den > 0)
    int64_t den = 1;                          // denominator (always > 0)
    // BigInt fields (valid when k == VK::BigInt). Little-endian base-2^64 limbs,
    // sign tracked separately. Shared so big values copy cheaply.
    std::shared_ptr<std::vector<uint64_t>> limbs;
    bool neg = false;                         // sign bit for big ints
    // Complex fields (valid when k == VK::Complex): rectangular a + bi.
    double re = 0.0;
    double im = 0.0;
    // Decimal fields (valid when k == VK::Decimal): value = sign * mant * 10^exp
    // with `mant` holding only ASCII digits (no sign, no dot). `dneg` is the
    // sign; `exp` may be negative. `mant` is empty only for the value zero.
    std::string mant;
    int64_t exp = 0;
    bool dneg = false;
    // BigFloat fields (valid when k == VK::BigFloat). The decimal text is a
    // lossless interchange form; precision is stored in binary bits.
    std::string bf;
    uint32_t bfPrec = 128;
    uint64_t ffiHandle = 0;                  // opaque id in the FFI registry
    void* ffiRawPointer = nullptr;            // temporary pointer for one FFI call
    // Mutable bytes buffer shared by VK::ByteArray and VK::View (zero-copy).
    // For VK::Bytes the immutable content lives in `s`; for ByteArray/View the
    // bytes live here so aliases observe in-place mutation.
    std::shared_ptr<std::string> bstr;
    size_t voff = 0;                          // view start offset
    size_t vlen = 0;                          // view length in bytes
    bool vreadonly = false;                   // view rejects in-place writes

    // containers (aliased)
    std::shared_ptr<std::vector<Value>> vec;                    // List/Set/Tuple
    std::shared_ptr<std::vector<std::pair<Value, Value>>> map;  // Dict, insertion order
    // A generator function owns a pull-driven frame. `vec` remains populated
    // for legacy eager generator expressions and materialized adapters.
    std::shared_ptr<GeneratorState> genState;

    // Arena accounting is shared across copied arena handles.  The current
    // Phase-0 arena remains an identity allocator, but retaining usage makes
    // reset/free_all observable and gives the stdlib facade a stable contract.
    std::shared_ptr<size_t> arenaUsed;

    // range
    int64_t lo = 0, hi = 0, step = 1;
    bool inclusive = false;
    bool sliceHasLo = false, sliceHasHi = false, sliceHasStep = false;

    // struct instance (copied by value)
    std::vector<std::pair<std::string, Value>> fields;

    // heap / weak
    std::shared_ptr<HeapObj> heap;
    std::weak_ptr<HeapObj> weak;

    // enum variant / result payload
    std::string typeName;                     // Struct name / Module name / Enum name
    std::string variant;                      // "ok" | "err" | enum variant
    std::vector<Value> payload;

    // functions
    const ast::Stmt* fn = nullptr;            // named FuncDef
    const ast::Expr* lam = nullptr;           // Lambda expr
    std::vector<Env> boundEnvs;               // closure envs (self env slot 0)
    Env env;                                  // defining environment

    BuiltinFn bi;                             // Builtin impl
    std::vector<std::string> biParams;        // named-arg positions for builtins
    std::vector<Value> boundSelf;             // receiver for bound methods (slot 0)
    // Stable pointer to a foreign scalar shim. It is only an optimization hint;
    // generic BuiltinFn dispatch remains the semantic fallback.
    void* ffiShim = nullptr;

    // runtime objects
    std::shared_ptr<ChanImpl> chan;
    std::shared_ptr<ThreadImpl> thread;
    std::shared_ptr<SyncImpl> sync;           // M9: Mutex/RwMutex/WaitGroup/Once/Cond/Atomic
    std::shared_ptr<FileImpl> file;           // shared cursor and open mode
    std::shared_ptr<SqliteImpl> sqlite;       // native sqlite3 connection
    int64_t deadlineMs = 0;                   // Timer (epoch ms)

    // ---- constructors -------------------------------------------------------
    static Value none() { return Value{}; }
    static Value boolean(bool v) { Value x; x.k = VK::Bool; x.b = v; return x; }
    static Value integer(int64_t v) { Value x; x.k = VK::Int; x.i = v; return x; }
    static Value floating(double v) { Value x; x.k = VK::Float; x.d = v; return x; }
    static Value bigint(std::vector<uint64_t> limbs, bool neg = false) {
        Value x; x.k = VK::BigInt;
        x.limbs = std::make_shared<std::vector<uint64_t>>(std::move(limbs));
        x.neg = neg;
        return x;
    }
    static Value str(std::string v) { Value x; x.k = VK::Str; x.s = std::move(v); return x; }
    static Value symbol(std::string v, uint64_t id) {
        Value x; x.k = VK::Symbol; x.s = std::move(v); x.symbolId = id; return x;
    }
    static Value bytes(std::string v) { Value x; x.k = VK::Bytes; x.s = std::move(v); return x; }
    static Value ffiHandleV(uint64_t id) { Value x; x.k = VK::FfiHandle; x.ffiHandle = id; return x; }
    static Value ffiPointer(void* pointer) {
        Value x; x.k = VK::Ptr; x.ffiRawPointer = pointer; return x;
    }
    static Value byteArray(std::string v) {
        Value x; x.k = VK::ByteArray;
        x.bstr = std::make_shared<std::string>(std::move(v));
        return x;
    }
    static Value view(std::shared_ptr<std::string> buf, size_t off, size_t len,
                      bool readonly) {
        Value x; x.k = VK::View;
        x.bstr = std::move(buf); x.voff = off; x.vlen = len;
        x.vreadonly = readonly;
        return x;
    }
    static Value complexNum(double re, double im) {
        Value x; x.k = VK::Complex; x.re = re; x.im = im; return x;
    }
    static Value decimalNum(std::string mant, int64_t exp, bool dneg = false) {
        Value x; x.k = VK::Decimal;
        x.mant = std::move(mant); x.exp = exp; x.dneg = dneg;
        return x;
    }
    static Value bigFloatNum(std::string text, uint32_t prec = 128) {
        Value x; x.k = VK::BigFloat; x.bf = std::move(text); x.bfPrec = prec; return x;
    }
    static Value chr(char32_t c) { Value x; x.k = VK::Char; x.ch = c; return x; }
    static Value list(std::vector<Value> vs = {}) {
        Value x; x.k = VK::List;
        x.vec = std::make_shared<std::vector<Value>>(std::move(vs));
        trackValueVec(x.vec);
        return x;
    }
    static Value tuple(std::vector<Value> vs) {
        Value x; x.k = VK::Tuple;
        x.vec = std::make_shared<std::vector<Value>>(std::move(vs));
        trackValueVec(x.vec);
        return x;
    }
    static Value set(std::vector<Value> vs = {}) {
        Value x; x.k = VK::Set;
        x.vec = std::make_shared<std::vector<Value>>(std::move(vs));
        trackValueVec(x.vec);
        return x;
    }
    static Value dict() {
        Value x; x.k = VK::Dict;
        x.map = std::make_shared<std::vector<std::pair<Value, Value>>>();
        trackValueMap(x.map);
        return x;
    }
    static Value deque(std::vector<Value> vs = {}, int64_t maxlen = -1) {
        Value x; x.k = VK::Deque;
        x.vec = std::make_shared<std::vector<Value>>(std::move(vs));
        x.i = maxlen;
        trackValueVec(x.vec);
        return x;
    }
    static Value counter() {
        Value x; x.k = VK::Counter;
        x.map = std::make_shared<std::vector<std::pair<Value, Value>>>();
        trackValueMap(x.map);
        return x;
    }
    static Value rangeV(int64_t lo, int64_t hi, bool incl) {
        Value x; x.k = VK::Range; x.lo = lo; x.hi = hi; x.inclusive = incl;
        return x;
    }
    static Value sliceV(int64_t lo, bool hasLo, int64_t hi, bool hasHi,
                        int64_t step, bool hasStep) {
        Value x; x.k = VK::Slice; x.lo = lo; x.hi = hi; x.step = step;
        x.sliceHasLo = hasLo; x.sliceHasHi = hasHi; x.sliceHasStep = hasStep;
        return x;
    }
    static Value ellipsisV() { Value x; x.k = VK::Ellipsis; return x; }
    static Value structV(std::string name) {
        Value x; x.k = VK::Struct; x.typeName = std::move(name);
        return x;
    }
    static Value enumV(std::string ename, std::string varName) {
        Value x; x.k = VK::EnumV; x.typeName = std::move(ename);
        x.variant = std::move(varName);
        return x;
    }
    static Value resultOk(Value v) {
        Value x; x.k = VK::Result; x.variant = "ok";
        x.payload.push_back(std::move(v)); return x;
    }
    static Value resultErr(Value e) {
        Value x; x.k = VK::Result; x.variant = "err";
        x.payload.push_back(std::move(e)); return x;
    }
    static Value module(std::string name) {
        Value x; x.k = VK::Module; x.typeName = std::move(name);
        return x;
    }
    static Value gen(std::vector<Value> vs) {
        Value x; x.k = VK::Gen;
        x.vec = std::make_shared<std::vector<Value>>(std::move(vs));
        trackValueVec(x.vec);
        return x;
    }
    static Value lazyGen(std::shared_ptr<GeneratorState> state) {
        Value x; x.k = VK::Gen; x.genState = std::move(state); return x;
    }

    bool isNone() const { return k == VK::None; }
};

// Pull-driven generator frame. A producer executes the ordinary Kirn body on
// its own suspended stack; each yield hands one value to the consumer and
// blocks until the next() request. This gives generator functions real
// resumable locals/loop state without making the tree-walker duplicate its
// statement semantics in a second state-machine interpreter.
struct GeneratorState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Value> values;
    std::thread worker;
    std::exception_ptr error;
    std::function<bool(Value&)> pull;
    std::function<void()> closer;
    bool demand = false;
    bool done = false;
    bool closed = false;

    ~GeneratorState() { close(); }

    void yield(Value value) {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return demand || closed; });
        if (closed) return;
        demand = false;
        values.push_back(std::move(value));
        cv.notify_all();
        cv.wait(lock, [this] { return demand || closed; });
    }

    void finish() {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
        cv.notify_all();
    }

    void fail(std::exception_ptr ep) {
        std::lock_guard<std::mutex> lock(mutex);
        error = std::move(ep);
        done = true;
        cv.notify_all();
    }

    bool next(Value& out) {
        if (pull) return pull(out);
        std::unique_lock<std::mutex> lock(mutex);
        if (values.empty() && !done) {
            demand = true;
            cv.notify_all();
            cv.wait(lock, [this] { return !values.empty() || done; });
        }
        if (!values.empty()) {
            out = std::move(values.front());
            values.pop_front();
            lock.unlock();
            cv.notify_all();
            return true;
        }
        auto ep = error;
        lock.unlock();
        if (ep) std::rethrow_exception(ep);
        if (worker.joinable() && worker.get_id() != std::this_thread::get_id())
            worker.join();
        return false;
    }

    void close() {
        std::function<void()> cleanup;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) return;
            closed = true;
            done = true;
            cleanup = std::move(closer);
        }
        cv.notify_all();
        if (worker.joinable() && worker.get_id() != std::this_thread::get_id())
            worker.join();
        if (cleanup) cleanup();
    }
};

// ---- rendering ---------------------------------------------------------------

// repr: inside containers; strings get quotes, etc.
std::string repr(const Value& v);
// to_str: top-level print conversion; strings bare.
std::string toStr(const Value& v);
bool truthy(const Value& v);

} // namespace interp
} // namespace kirn
