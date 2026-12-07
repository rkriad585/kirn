#pragma once
// Tree-walking interpreter over the typed AST (plan §10.4, roadmap Phase 1).
// Correctness vehicle for the corpus; the MIR/LLVM backend supersedes it later.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "interp/value.h"
#include "ffi/ffi.h"
#include "vm/compiler.h"

namespace kirn {

namespace interp {

struct ChanImpl {
    std::mutex m;
    std::condition_variable cv;
    struct Slot { bool got = false; bool closed = false; Value v; };
    void send(Value v);
    Slot recv();
    Slot tryRecv();
    size_t size();
    void close();
    std::deque<Value> q;
    size_t cap = 0;
    bool closed = false;
};

struct ThreadImpl {
    std::thread th;
    bool joined = false;
    // POWER_PLAN §2: a task captures its return value so `await task` can read
    // it. `done` is set (with the lock held) once the body returns or panics.
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool panicked = false;
    std::string panicMsg;
    std::vector<std::string> panicFrames;
    // POWER_PLAN §2.10: a task body that `raise`s is not a panic. Capture the
    // payload so `await task` (and `ThreadH.join()`) can re-raise it as a
    // catchable exception, preserving the message instead of losing it to the
    // generic "unknown error in task" panic.
    bool raised = false;
    Value raiseValue;
    Value result;
    // POWER_PLAN §2.3: cooperative cancellation. `abort()` flags the handle;
    // awaiting it then yields `none` instead of blocking, and `is_finished()`
    // reports true. Kirn tasks are eager OS threads, so the body itself is not
    // interrupted (there is no drop/cancellation unwinding); the thread is
    // still joined at interpreter shutdown.
    std::atomic<bool> aborted{false};
    bool scheduled = false;
};

// A bounded work-stealing executor for eager async tasks. Each worker owns a
// deque (LIFO locally, FIFO when stolen), which keeps short chains cache-local
// while allowing idle workers to take work from busy workers.
class TaskScheduler {
public:
    using Job = std::function<void()>;

    TaskScheduler() = default;
    ~TaskScheduler();
    void start(size_t workers);
    void enqueue(Job job);
    bool runOne();
    size_t size() const { return queues_.size(); }
    static size_t workerIndex();
    static bool helpCurrent();
    void shutdown();

private:
    struct Queue {
        std::mutex m;
        std::deque<Job> jobs;
    };
    std::vector<std::unique_ptr<Queue>> queues_;
    std::vector<std::thread> workers_;
    std::mutex wakeM_;
    std::condition_variable wakeCv_;
    std::atomic<bool> stopping_{false};
    std::atomic<size_t> nextQueue_{0};
    static thread_local TaskScheduler* current_;
    static thread_local size_t currentIndex_;
    bool take(size_t index, Job& job);
    void worker(size_t index);
};

// Non-local control flow.
struct SignalReturn { Value v; };
struct SignalBreak { std::string label; };    // empty = unlabeled
struct SignalContinue { std::string label; };
struct PanicSignal {
    std::string msg;
    std::vector<std::string> frames;    // source-level call stack (outermost first)
};
struct SignalRaise { Value errResult; };
// Cooperative task cancellation, handled separately from user panics.
struct SignalCancel {};
struct SignalGoto { std::string label; };
// `gather <expr>,` emits this to the enclosing `gather { ... }` loop.
// kind==Done appends `value` to the worklist; kind==Stop (from a bare
// `gather stop,` — not yet exposed) would end collection. Only Done is used.
struct SignalGather { bool stop = false; Value value; };

extern thread_local std::vector<std::string> g_panicFrames;
extern thread_local ThreadImpl* g_currentTask;

// RAII guard recording one source-level call frame for panic backtraces.
// Pushed at user-function/lambda entry; popped on any exit (incl. exceptions).
class CallFrameGuard {
public:
    CallFrameGuard(std::string name, uint32_t line, uint32_t col);
    ~CallFrameGuard();
    CallFrameGuard(const CallFrameGuard&) = delete;
    CallFrameGuard& operator=(const CallFrameGuard&) = delete;
};

[[noreturn]] void panicHere(const std::string& msg);

struct Deferred {
    Value callee;                 // resolved at registration time
    std::vector<Value> args;
};

class Interpreter {
public:
    explicit Interpreter(const ast::Stmt& program);
    ~Interpreter();
    Value run(bool testMode = false); // executes entry and optional @[test] fns
    void setProgramArgs(const std::vector<std::string>& args) { argv_ = args; }

private:
    using Expr = ast::Expr;
    using Stmt = ast::Stmt;

    // ---- program tables (built once, read-only after setup) -------------------
    std::unordered_map<std::string, const Stmt*> funcs_;
    std::unordered_map<std::string, const Stmt*> structs_;
    std::unordered_map<std::string, const Stmt*> enums_;
    std::unordered_map<std::string, const Stmt*> traits_;
    // Defining module environment per struct, so a method body resolves the
    // module's own consts/imports (not just the entry file's globals).
    std::unordered_map<std::string, Env> structEnv_;
    // Names deliberately exposed through a file-backed module. The module
    // environment also contains private helpers so exported functions can
    // call them, but moduleMember must not leak those helpers to consumers.
    std::unordered_map<std::string, std::unordered_set<std::string>> moduleExports_;
    // Runtime Tier-2 decorators applied to methods.  Keep the wrapped value
    // per declaration so recursive calls do not re-apply the decorator.
    std::unordered_map<const Stmt*, Value> methodDecorators_;
    struct MethodCacheEntry {
        const Stmt* method = nullptr;
        Env env;
    };
    mutable std::mutex methodCacheM_;
    std::unordered_map<std::string, MethodCacheEntry> methodCache_;
    struct ImplEntry {
        std::string traitName, typeName;
        std::unordered_map<std::string, const Stmt*> methods;
        Env env;
    };
    std::vector<ImplEntry> impls_;

    Env globals_;
    // `bucket` store: a separate namespace of parked values (offloaded from
    // memory). `bucket x = v` parks x here (invisible to normal lookup);
    // `bucket release x` moves it back to normal variables.
    std::unordered_map<std::string, Value> bucket_;
    // defer frames are per-thread: spawned threads run runFunc concurrently
    std::mutex defersM_;
    std::map<std::thread::id, std::vector<std::vector<Deferred>>> defers_;

    // `using`/RAII drop frames, per-thread and per-block (LIFO). A value is
    // registered in the innermost frame when its `using` declaration runs and
    // released when that block exits, on normal completion or on unwind.
    std::mutex usingsM_;
    std::map<std::thread::id, std::vector<std::vector<Value>>> usings_;
    void registerUsing(const Value& v);
    // M4: ordinary local declarations with a Drop/context-manager protocol
    // are released automatically at their lexical block boundary. `using`
    // calls the same registration path explicitly.
    void registerAutoDrop(const Value& v);
    void runUsingFrame(std::thread::id tid);
    // Release one value's resources by calling drop/__del__/exit/__exit when
    // the receiver has one (MISSING_PLAN M4: `using` frames + `drop(value)`).
    void releaseValue(const Value& v);
    // Declared non-self parameter count of a struct method, or -1 when the
    // receiver has no such method. Used by `with` to hand PEP 343 exception
    // info to a 3-parameter exit() without breaking the 0-parameter form.
    int structMethodArity(const Value& v, const std::string& name);

    std::mutex threadsM_;
    std::vector<std::shared_ptr<ThreadImpl>> threads_;
    std::unique_ptr<TaskScheduler> taskScheduler_;
    // POWER_PLAN §2.10: rotates the starting arm of an unbiased `select` so a
    // permanently-ready arm cannot starve the others. `select biased` pins 0.
    size_t selectTurn_ = 0;

    // program arguments surfaced as os.args()
    std::vector<std::string> argv_;

    // First-party framework decorators register metadata through the reflect
    // module. Keep the callable itself in the record so routers and adapters
    // can invoke the exact decorated handler without re-running decorators.
    std::vector<Value> routeDecorators_;
    std::vector<Value> injectionDecorators_;
    std::vector<Value> jsonDecorators_;
    std::vector<Value> bindingDecorators_;
    uint64_t rngState_ = 0x9e3779b97f4a7c15ULL;

    // ---- setup -----------------------------------------------------------------
    void collectProgram(const Stmt& program);
    const Stmt* program_ = nullptr;
    bool collected_ = false;

    // Single inheritance merge: `class Sub extends Base` desugars to a StructDef
    // whose baseName records the base. We materialize the *effective* derived
    // node (base fields/protocols merged, derived methods overriding) once in
    // collectProgram and own it here, so makeStruct/invokeMethod/memberRead work
    // unchanged against the merged fields+methods.
    std::vector<std::unique_ptr<ast::Stmt>> inheritedStructNodes_;
    void mergeInheritance();

    // ---- statements / expressions ----------------------------------------------
    void execBlock(const std::vector<ast::StmtP>& body, Env env);
    void exec(const Stmt& s, Env env);
    Value eval(const Expr& e, Env env);
    Value evalParallelDecoratorExpr(const Expr& e, Env env);

    // calls & members
    using NamedArgs = std::vector<std::pair<std::string, Value>>;
    Value callValue(Value callee, std::vector<Value> args, int line, int col);
    Value runFunc(const Stmt* fn, std::vector<Value> pos, NamedArgs named,
                  Env closure, Value* selfOut = nullptr);
    Value runLambda(const Expr* lam, std::vector<Value> args, Env closure);
    Value invokeMethod(Value obj, const std::string& name,
                       std::vector<Value> pos, NamedArgs named, Env env,
                       int line, int col, Value* selfOut);
    Value memberRead(const Value& obj, const std::string& name, int line, int col);
    void memberWrite(Value& obj, const std::string& name, Value v, int line, int col);
    Value* lvaluePtr(const Expr& e, Env env);
    void assignTo(const Expr& target, Value v, Env env);
    void bindDecl(const Expr& target, Value v, Env env);
    Deferred prepareDeferred(const Expr& callExpr, Env env);

    // operators
    Value binop(const std::string& op, const Value& l, const Value& r, int line, int col);
    bool hasStructMethod(const Value& v, const std::string& name);
    bool truthyValue(const Value& v);
    Value compareOne(const std::string& op, const Value& l, const Value& r);
    bool evalCmpChain(const Expr& b, Env env);
    bool valuesEqual(const Value& a, const Value& b);

    // constructors / iteration / patterns
    Value makeStruct(const std::string& name,
                     const std::vector<ast::CallArg>& args, Env env);
    Value makeHeapValue(const std::string& name,
                        const std::vector<ast::CallArg>& args, Env env);
    std::optional<Value> containerDefaultFor(const ast::TypeP& t);
    Value makeEnumV(const std::string& enumName, const std::string& variant,
                    const std::vector<ast::CallArg>& args, Env env,
                    int line, int col);
    void iterateSeq(const Value& seq,
                    const std::function<bool(Value&, Env&)>& body, Env env,
                    bool dictPairs = false);
    bool matchPat(const ast::Pat& p, const Value& v, Env env);

    // Legacy eager generator-expression sinks. Generator functions use the
    // pull-driven GeneratorState frame in value.h instead.
    std::vector<std::vector<Value>*> yieldSinks_;
    // `gather { ... }` worklist cap (prevents runaway infinite worklists).
    size_t gatherBudget_ = 1 << 20;
    void bindPat(const ast::Pat& p, const Value& v, Env env);   // assumes matched
    static bool isCmpOp(const std::string& op);
    // builtins / modules / formatting
    void installBuiltins();
    Value resolveModulePath(const std::string& dotted);
    Value moduleMember(const std::string& mod, const std::string& name);
    // real stdlib: load <dir>/<dotted/path>.kn as an isolated module namespace
    std::vector<std::string> stdlibDirs_;
    std::vector<std::pair<char, std::string>> preprocessorDefines_;
    std::map<std::string, std::string> embeddedSources_;  // baked-in modules
    std::map<std::string, Env> loadedModules_;
    std::map<std::string, std::shared_ptr<ffi::FfiModule>> ffiModules_;
    std::map<std::string, std::string> ffiEmbeddedPaths_;
    std::string goEmbeddedSource_;  // one cgo Go runtime per Kirn process
    std::mutex ffiLoadM_;
    ffi::FfiHandleRegistry ffiHandles_;
    // Foreign callbacks may synchronously invoke another registered callback
    // on the same interpreter thread. Keep cross-thread exclusion, but allow
    // that bounded re-entry without self-deadlocking the interpreter.
    std::recursive_mutex callbackM_;
    std::vector<void*> callbacks_;
    std::map<std::string, std::vector<ast::StmtP>> moduleAstCache_;
    Value loadModuleFile(const std::string& dotted);
    Value loadForeignModule(const std::string& language, const std::string& module);
    void registerDerivedSerdeTraits(const ast::Stmt& s, Env env);
    Value formatFString(const Expr& e, Env env);
    std::string applySpec(const std::string& text, const std::string& spec);
    Value sortList(Value listVal, const std::vector<ast::CallArg>& args, Env env);

    // concurrency
    Value spawnCall(const Expr& callExpr, Env env);
    Value selectExec(const Stmt& s, Env env);
    void shutdownThreads();

public:
    // ---- PLAN Phase 4: bytecode VM (vm/compiler.{h,cpp}, runtime.cpp) ------
    // Enable the bytecode-VM accelerator. After this, any user function whose
    // body is inside the VM core slice runs on the VM instead of the tree-walker;
    // all other functions keep their exact tree-walker behaviour.
    void enableVm();
    // Optional cycle collection. Reference counting remains the default;
    // --gc enables trial-deletion collection at explicit gc_collect() calls
    // and interpreter shutdown.
    void enableGc() { gcEnabled_ = true; }
    size_t collectGc();
    std::unique_ptr<vm::CompileResult> vmProg_;
    bool vmEnabled_ = false;
    bool gcEnabled_ = false;
    std::atomic<uint64_t> gcAllocations_{0};
    mutable std::mutex gcM_;
    bool vmProfileEnabled_ = false;
    bool vmJitEnabled_ = false;
    bool vmNativeJitEnabled_ = false;
    uint64_t vmHotThreshold_ = 1000;
    struct VmNativeJitEntry {
        using Fn = int64_t (*)(int64_t, bool*);
        void* handle = nullptr;
        Fn fn = nullptr;
    };
    mutable std::mutex vmProfileM_;
    std::unordered_map<std::string, uint64_t> vmCallCounts_;
    std::unordered_map<const vm::VmFunction*, std::shared_ptr<const std::vector<vm::Ins>>>
        vmQuickenedCode_;
    std::unordered_map<const vm::VmFunction*, std::shared_ptr<VmNativeJitEntry>>
        vmNativeJit_;
    void dumpVmProfile() const;
    const vm::VmFunction* vmFuncFor(const Stmt* fn) const;
    Value vmRunBody(const vm::VmFunction& vf, Env fenv);
    Value makeEnumVPos(const std::string& enumName, const std::string& variant,
                       std::vector<Value> pos, Env env);

    // ---- PLAN Phase 8.2: native codegen (src/backend/native.cpp) ----------
    // A "native" function is one lowered by the backend to real C++ for the
    // scalar subset (int/float/bool/char params & locals, arithmetic/comparison/
    // logical ops, if/while/for-range, returns, calls to other native fns). It
    // reads its scalar params from fenv and returns a scalar Value, bypassing
    // the tree-walker & VM bodies for that function. Preference in runFunc is:
    // native -> VM -> tree-walker. Only functions proven statically lowerable by
    // the backend are ever registered, so the typed read is sound.
    using NativeBody = std::function<Value(Env)>;
    void enableNative();
    void registerNative(const Stmt* fn, NativeBody body);
    const NativeBody* nativeFuncFor(const Stmt* fn) const;
    Value nativeRunBody(const NativeBody& nb, Env fenv, const Stmt* fn);
    std::unordered_map<const Stmt*, NativeBody> nativeFns_;
    bool nativeEnabled_ = false;

    // Reads a variable bound in `e` (walking parent scopes). Used by the code
    // generated by src/backend/native.cpp to pull scalar params out of the
    // caller's Env without exposing the EnvS layout.
    static Value nativeEnvVar(const Env& e, const std::string& name);
    // Narrow bridge for generated native callbacks that must invoke an
    // interpreter-owned function Value without exposing callValue itself.
    Value nativeInvoke(Value callee, std::vector<Value> args);
    // Bridge for native trait-object calls. The active native invocation binds
    // the interpreter on the current thread before generated code dispatches.
    Value nativeInvokeMethod(Value obj, const std::string& name,
                             std::vector<Value> args);
    Value nativeWrapFunction(BuiltinFn fn);

    // entry used by spawned threads / async tasks. When `t` is non-null the
    // return value (or panic) is captured for `await`.
    void threadEntry(Value callee, std::vector<Value> args,
                     std::shared_ptr<ThreadImpl> t = nullptr);
    // Spawn an async task running `callee` (a VK::Fn function or `async fn`
    // closure) with `args` and return a `Task[T]` (a VK::ThreadH) handle
    // (POWER_PLAN §2).
    Value spawnTask(Value callee, std::vector<Value> args);
    // `await task`: block until the task finishes and return its result.
    Value awaitTask(const Value& task);
    // directories searched for stdlib modules (dotted imports -> files)
    void addStdlibDir(const std::string& dir) { stdlibDirs_.push_back(dir); }
    void addPreprocessorDefine(char kind, const std::string& spec) {
        preprocessorDefines_.emplace_back(kind, spec);
    }
    // sources embedded at build time; win over every disk search path
    void addEmbeddedSource(const std::string& name, const std::string& src) {
        std::string key;
        for (char c : name)
            key += (c == '.' || c == '/' || c == '\\') ? '/' : c;
        embeddedSources_[key] = src;
    }
};

// Generated native code uses this free bridge so trait-object dispatch can
// remain dynamic without exposing Interpreter's private call machinery.
Value nativeInvokeMethod(Value obj, const std::string& name,
                         std::vector<Value> args);
bool nativeValueEqual(const Value& a, const Value& b);

} // namespace interp
} // namespace kirn
