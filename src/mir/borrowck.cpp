#include "mir/borrowck.h"

#include <charconv>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace kirn::mir {
namespace {

bool localIndex(const Inst& in, uint32_t& out) {
    if (in.opName.empty()) return false;
    const char* first = in.opName.data();
    const char* last = first + in.opName.size();
    auto r = std::from_chars(first, last, out);
    return r.ec == std::errc{} && r.ptr == last;
}

struct PlaceKey {
    uint32_t local = UINT32_MAX;
    // Empty is the whole local. A field path is field-sensitive; index paths
    // are intentionally represented as [?] until MIR carries stable index
    // place identities, so unknown indexing remains conservative.
    std::string path;
};

bool pathOverlaps(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty() || a == "[?]" || b == "[?]") return true;
    return a == b || (a.size() < b.size() && b.rfind(a + ".", 0) == 0) ||
           (b.size() < a.size() && a.rfind(b + ".", 0) == 0);
}

bool placeOverlaps(const PlaceKey& a, const PlaceKey& b) {
    return a.local == UINT32_MAX || b.local == UINT32_MAX ||
           (a.local == b.local && pathOverlaps(a.path, b.path));
}

std::string constantIndexName(const Func& f, Value value) {
    for (const Block& block : f.blocks) {
        for (const Inst& in : block.insts) {
            if (in.result == value && in.op == Op::Const)
                return in.opName;
        }
    }
    return {};
}

// Recover a field-sensitive place behind an address operand. Unknown or
// indirect values retain the UINT32_MAX local so callers continue to reject
// them conservatively.
PlaceKey placeKey(const Func& f, Value value,
                  std::unordered_set<Value>& visiting) {
    if (value == NO_VALUE || !visiting.insert(value).second) return {};
    for (const Block& block : f.blocks) {
        for (const Inst& in : block.insts) {
            if (in.result != value) continue;
            uint32_t local = 0;
            if (in.op == Op::Load && localIndex(in, local)) return {local, {}};
            if ((in.op == Op::Field || in.op == Op::Index || in.op == Op::Cast) &&
                !in.args.empty()) {
                PlaceKey base = placeKey(f, in.args[0], visiting);
                if (in.op == Op::Field && base.local != UINT32_MAX)
                    base.path += "." + in.opName;
                else if (in.op == Op::Index && base.local != UINT32_MAX) {
                    const std::string index = in.args.size() > 1
                        ? constantIndexName(f, in.args[1]) : std::string{};
                    base.path += index.empty() ? "[?]" : "[" + index + "]";
                }
                return base;
            }
            return {};
        }
    }
    return {};
}

struct FunctionBorrowState {
    struct Borrow {
        bool active = false;
        bool mutableBorrow = false;
        uint32_t sourceLocal = UINT32_MAX;
        std::string sourcePath;
        ast::Span origin{};
    };

    std::vector<Borrow> valueBorrows;
    std::vector<Borrow> localBorrows;
    std::vector<bool> localMoved;
    std::vector<bool> capturedLocals;

    explicit FunctionBorrowState(const Func& f)
        : valueBorrows(f.valueTypes.size()),
          localBorrows(f.localTypes.size()),
          localMoved(f.localTypes.size(), false),
          capturedLocals(f.localTypes.size(), false) {}

    Borrow borrow(Value v) const {
        return v != NO_VALUE && v < valueBorrows.size() ? valueBorrows[v] : Borrow{};
    }
};

struct Checker {
    const Program& program;
    std::vector<Violation> violations;
    std::unordered_set<std::string> reported;

    void bad(const Inst& in, std::string message,
             const ast::Span* noteSpan = nullptr,
             const char* noteMessage = nullptr) {
        // CFG joins can revisit an instruction while the dataflow fixpoint is
        // converging. Keep diagnostics stable and report each source failure
        // once, like rustc's primary-span diagnostics.
        std::string key = std::to_string(in.span.line) + ":" +
                          std::to_string(in.span.col) + ":" + message;
        if (reported.insert(key).second) {
            Violation v{in.span, std::move(message), {}};
            if (noteSpan && noteSpan->line != 0)
                v.notes.push_back(Violation::Note{*noteSpan,
                    noteMessage ? noteMessage : "borrow originates here"});
            violations.push_back(std::move(v));
        }
    }

    static const FunctionBorrowState::Borrow* borrowedPlace(
        const FunctionBorrowState& state, const PlaceKey& place) {
        for (const auto& b : state.valueBorrows)
            // UINT32_MAX is the conservative join state: the value may carry
            // a borrow from different locals on different incoming CFG edges.
            // It must protect every local rather than silently protecting none.
            if (b.active && placeOverlaps({b.sourceLocal, b.sourcePath}, place))
                return &b;
        for (const auto& b : state.localBorrows)
            if (b.active && placeOverlaps({b.sourceLocal, b.sourcePath}, place))
                return &b;
        return nullptr;
    }

    static const FunctionBorrowState::Borrow* borrowedLocal(
        const FunctionBorrowState& state, uint32_t local) {
        return borrowedPlace(state, {local, {}});
    }

    static bool nonEscapingReferenceParameter(const Func& f, size_t paramIndex) {
        if (paramIndex >= f.sig.params.size() || paramIndex >= f.paramLocals.size())
            return false;
        const auto& param = f.sig.params[paramIndex];
        if (!param || !param->is(sema::TyK::Ref)) return false;
        if (f.sig.ret && f.sig.ret->is(sema::TyK::Ref)) return false;

        const uint32_t paramLocal = f.paramLocals[paramIndex];
        std::unordered_set<Value> taintedValues;
        std::unordered_set<uint32_t> taintedLocals;
        auto tainted = [&](Value v) { return taintedValues.count(v) != 0; };
        auto markResultFromArgs = [&](const Inst& in) {
            if (in.result == NO_VALUE) return;
            for (Value arg : in.args) {
                if (tainted(arg)) {
                    taintedValues.insert(in.result);
                    return;
                }
            }
        };

        // A small intraprocedural escape summary: values derived from this
        // reference parameter may be copied and dereferenced, but not returned,
        // sent to another call, or written outside a local slot. This mirrors
        // Go's parameter tags while keeping the state explicit in MIR.
        for (const Block& block : f.blocks) {
            for (const Inst& in : block.insts) {
                if (in.op == Op::Load && in.result != NO_VALUE) {
                    uint32_t local = 0;
                    if (localIndex(in, local) &&
                        (local == paramLocal || taintedLocals.count(local)))
                        taintedValues.insert(in.result);
                }
                if (in.op == Op::Store && !in.args.empty()) {
                    uint32_t local = 0;
                    if (tainted(in.args[0])) {
                        if (!localIndex(in, local)) return false;
                        taintedLocals.insert(local);
                    } else if (localIndex(in, local)) {
                        taintedLocals.erase(local);
                    }
                }
                if (in.op == Op::FieldStore || in.op == Op::IndexStore) {
                    // The final operand is the value being written. Storing a
                    // reference parameter into any aggregate place lets it
                    // outlive this call frame, regardless of whether the
                    // destination is a field, list, tuple, or map slot.
                    if (!in.args.empty() && tainted(in.args.back())) return false;
                }
                if (in.op == Op::DerefStore && in.args.size() >= 2 &&
                    tainted(in.args[1]))
                    return false;
                if (in.op == Op::Ret) {
                    for (Value arg : in.args)
                        if (tainted(arg)) return false;
                }
                if (in.op == Op::Call || in.op == Op::CallIndirect) {
                    for (Value arg : in.args)
                        if (tainted(arg)) return false;
                }
                if (in.op == Op::EnvStore) {
                    for (Value arg : in.args)
                        if (tainted(arg)) return false;
                }
                if (in.op == Op::CaptureRef && in.result != NO_VALUE) {
                    uint32_t local = 0;
                    if (localIndex(in, local) &&
                        (local == paramLocal || taintedLocals.count(local)))
                        taintedValues.insert(in.result);
                }
                if (in.op == Op::MakeClosure) {
                    for (Value arg : in.args)
                        if (tainted(arg)) return false;
                }
                if (in.op == Op::BucketPark) {
                    for (Value arg : in.args)
                        if (tainted(arg)) return false;
                }
                if (in.op == Op::Phi || in.op == Op::Cast ||
                    in.op == Op::Index || in.op == Op::Field ||
                    in.op == Op::MakeList || in.op == Op::MakeSet ||
                    in.op == Op::MakeTuple || in.op == Op::MakeDict ||
                    in.op == Op::MakeStruct || in.op == Op::MakeEnum ||
                    in.op == Op::Aggregate || in.op == Op::Comprehension)
                    markResultFromArgs(in);
                // Dereferencing a reference produces its pointee, not another
                // reference, so Unary `*` deliberately does not propagate taint.
                if (in.op == Op::Unary && in.opName != "*")
                    markResultFromArgs(in);
            }
        }
        return true;
    }

    static void releaseBorrowOwner(FunctionBorrowState& state, uint32_t local) {
        if (local >= state.localBorrows.size() || !state.localBorrows[local].active)
            return;
        const auto owned = state.localBorrows[local];
        state.localBorrows[local] = {};

        // Keep the SSA values alive when another local owns the same borrow;
        // otherwise an overwrite or `del` would leave a stale region forever.
        for (size_t i = 0; i < state.localBorrows.size(); ++i) {
            if (state.localBorrows[i].active &&
                state.localBorrows[i].sourceLocal == owned.sourceLocal &&
                state.localBorrows[i].sourcePath == owned.sourcePath &&
                state.localBorrows[i].origin.line == owned.origin.line &&
                state.localBorrows[i].origin.col == owned.origin.col)
                return;
        }
        for (auto& value : state.valueBorrows) {
            if (value.active && value.sourceLocal == owned.sourceLocal &&
                value.sourcePath == owned.sourcePath &&
                value.origin.line == owned.origin.line &&
                value.origin.col == owned.origin.col)
                value = {};
        }
    }

    void run() {
        for (const Func& f : program.funcs) runFunction(f);
    }

    void runFunction(const Func& f) {
        using State = FunctionBorrowState;
        const size_t n = f.blocks.size();
        std::vector<std::optional<State>> entry;
        entry.reserve(n);
        for (size_t i = 0; i < n; ++i) entry.emplace_back();
        std::deque<BlockId> work;
        entry[0].emplace(f);
        work.push_back(0);

        // Compute backward liveness over the verified CFG. A borrow owner can
        // end after its last local use, but a derived SSA value may keep the
        // region alive until a later instruction consumes it. Keeping both
        // sets prevents the classic premature-release bug at `p`'s load.
        std::vector<std::unordered_set<uint32_t>> localIn(n);
        std::vector<std::unordered_set<Value>> valueIn(n);
        std::vector<std::vector<std::unordered_set<uint32_t>>> localAfter(n);
        std::vector<std::vector<std::unordered_set<Value>>> valueAfter(n);
        bool livenessChanged = true;
        while (livenessChanged) {
            livenessChanged = false;
            for (size_t reverse = n; reverse-- > 0;) {
                const Block& block = f.blocks[reverse];
                std::unordered_set<uint32_t> locals;
                std::unordered_set<Value> values;
                for (BlockId succ : block.succs) {
                    if (succ >= n) continue;
                    locals.insert(localIn[succ].begin(), localIn[succ].end());
                    values.insert(valueIn[succ].begin(), valueIn[succ].end());
                }
                for (auto it = block.insts.rbegin(); it != block.insts.rend(); ++it) {
                    const Inst& in = *it;
                    if (in.op == Op::Store) {
                        uint32_t local = 0;
                        if (localIndex(in, local)) locals.erase(local);
                    } else if (in.op == Op::Load || in.op == Op::Move ||
                               in.op == Op::CaptureRef) {
                        uint32_t local = 0;
                        if (localIndex(in, local)) locals.insert(local);
                    }
                    for (Value arg : in.args) values.insert(arg);
                    if (in.result != NO_VALUE) values.erase(in.result);
                }
                if (locals != localIn[reverse] || values != valueIn[reverse]) {
                    localIn[reverse] = std::move(locals);
                    valueIn[reverse] = std::move(values);
                    livenessChanged = true;
                }
            }
        }
        for (size_t id = 0; id < n; ++id) {
            const Block& block = f.blocks[id];
            localAfter[id].resize(block.insts.size());
            valueAfter[id].resize(block.insts.size());
            auto locals = std::unordered_set<uint32_t>{};
            auto values = std::unordered_set<Value>{};
            for (BlockId succ : block.succs) {
                if (succ >= n) continue;
                locals.insert(localIn[succ].begin(), localIn[succ].end());
                values.insert(valueIn[succ].begin(), valueIn[succ].end());
            }
            for (size_t reverse = block.insts.size(); reverse-- > 0;) {
                localAfter[id][reverse] = locals;
                valueAfter[id][reverse] = values;
                const Inst& in = block.insts[reverse];
                if (in.op == Op::Store) {
                    uint32_t local = 0;
                    if (localIndex(in, local)) locals.erase(local);
                } else if (in.op == Op::Load || in.op == Op::Move ||
                           in.op == Op::CaptureRef) {
                    uint32_t local = 0;
                    if (localIndex(in, local)) locals.insert(local);
                }
                for (Value arg : in.args) values.insert(arg);
                if (in.result != NO_VALUE) values.erase(in.result);
            }
        }

        auto merge = [](State& into, const State& from) {
            bool changed = false;
            for (size_t i = 0; i < into.localMoved.size(); ++i) {
                const bool moved = into.localMoved[i] || from.localMoved[i];
                changed = changed || moved != into.localMoved[i];
                into.localMoved[i] = moved;
                const bool captured = into.capturedLocals[i] || from.capturedLocals[i];
                changed = changed || captured != into.capturedLocals[i];
                into.capturedLocals[i] = captured;
            }
            for (size_t i = 0; i < into.localBorrows.size(); ++i) {
                const auto old = into.localBorrows[i];
                auto joined = old;
                if (from.localBorrows[i].active) {
                    joined.active = true;
                    joined.mutableBorrow = joined.mutableBorrow ||
                                           from.localBorrows[i].mutableBorrow;
                    if (!old.active || old.sourceLocal != from.localBorrows[i].sourceLocal)
                        joined.sourceLocal = UINT32_MAX;
                    if (!old.active || old.sourcePath != from.localBorrows[i].sourcePath)
                        joined.sourcePath.clear();
                }
                changed = changed || joined.active != old.active ||
                          joined.mutableBorrow != old.mutableBorrow ||
                          joined.sourceLocal != old.sourceLocal ||
                          joined.sourcePath != old.sourcePath;
                into.localBorrows[i] = joined;
            }
            for (size_t i = 0; i < into.valueBorrows.size(); ++i) {
                const auto old = into.valueBorrows[i];
                auto joined = old;
                if (from.valueBorrows[i].active) {
                    joined.active = true;
                    joined.mutableBorrow = joined.mutableBorrow ||
                                           from.valueBorrows[i].mutableBorrow;
                    if (!old.active || old.sourceLocal != from.valueBorrows[i].sourceLocal)
                        joined.sourceLocal = UINT32_MAX;
                    if (!old.active || old.sourcePath != from.valueBorrows[i].sourcePath)
                        joined.sourcePath.clear();
                }
                changed = changed || joined.active != old.active ||
                          joined.mutableBorrow != old.mutableBorrow ||
                          joined.sourceLocal != old.sourceLocal ||
                          joined.sourcePath != old.sourcePath;
                into.valueBorrows[i] = joined;
            }
            return changed;
        };

        while (!work.empty()) {
            const BlockId id = work.front();
            work.pop_front();
            if (id >= f.blocks.size() || !entry[id]) continue;
            State state = *entry[id];
            const Block& block = f.blocks[id];
            for (size_t instIndex = 0; instIndex < block.insts.size(); ++instIndex) {
                const Inst& in = block.insts[instIndex];
                const State::Borrow resultBorrow = [&] {
                    if (in.op == Op::Unary &&
                        (in.opName == "&" || in.opName == "&mut")) {
                        PlaceKey source;
                        if (!in.args.empty()) {
                            std::unordered_set<Value> visiting;
                            source = placeKey(f, in.args[0], visiting);
                        }
                        return State::Borrow{true, in.opName == "&mut",
                                             source.local, source.path, in.span};
                    }
                    if (in.op == Op::Load) {
                        uint32_t local = 0;
                        return localIndex(in, local) &&
                               local < state.localBorrows.size()
                                   ? state.localBorrows[local]
                                   : State::Borrow{};
                    }
                    if (in.op == Op::CaptureRef) {
                        uint32_t local = 0;
                        return localIndex(in, local) &&
                               local < state.localBorrows.size()
                                   ? state.localBorrows[local]
                                   : State::Borrow{};
                    }
                    const bool carriesBorrow =
                        in.op == Op::Cast || in.op == Op::Index || in.op == Op::Field ||
                        in.op == Op::MakeList || in.op == Op::MakeSet ||
                        in.op == Op::MakeTuple || in.op == Op::MakeDict ||
                        in.op == Op::MakeStruct || in.op == Op::MakeEnum ||
                        in.op == Op::MakeClosure ||
                        in.op == Op::Aggregate || in.op == Op::Comprehension ||
                        in.op == Op::Phi;
                    if (carriesBorrow) {
                        State::Borrow joined;
                        bool found = false;
                        auto add = [&](Value value) {
                            const auto borrow = state.borrow(value);
                            if (!borrow.active) return;
                            if (!found) {
                                joined = borrow;
                                found = true;
                                return;
                            }
                            joined.active = true;
                            joined.mutableBorrow = joined.mutableBorrow &&
                                                    borrow.mutableBorrow;
                            if (joined.sourceLocal != borrow.sourceLocal) {
                                joined.sourceLocal = UINT32_MAX;
                                joined.sourcePath.clear();
                            } else if (joined.sourcePath != borrow.sourcePath) {
                                joined.sourcePath.clear();
                            }
                        };
                        for (Value value : in.args) add(value);
                        for (const auto& incoming : in.incoming) add(incoming.val);
                        if (found) return joined;
                    }
                    return State::Borrow{};
                }();
                if (in.op == Op::Unary && resultBorrow.active) {
                    const auto* active = borrowedPlace(
                        state, {resultBorrow.sourceLocal, resultBorrow.sourcePath});
                    if (resultBorrow.mutableBorrow && active) {
                        bad(in, "cannot create a mutable borrow while the local is borrowed",
                            &active->origin, "existing borrow created here");
                    } else if (!resultBorrow.mutableBorrow &&
                               borrowedPlace(state, {resultBorrow.sourceLocal,
                                                     resultBorrow.sourcePath})) {
                        const auto* mutableActive = borrowedPlace(
                            state, {resultBorrow.sourceLocal, resultBorrow.sourcePath});
                        bad(in, "cannot create a shared borrow while the local is mutably borrowed",
                            &mutableActive->origin, "mutable borrow created here");
                    }
                }
                if (in.op == Op::Move) {
                    uint32_t local = 0;
                    if (localIndex(in, local) && local < state.localMoved.size()) {
                        if (const auto* borrow = borrowedLocal(state, local))
                            bad(in, "cannot move a local while it is borrowed",
                                &borrow->origin, "borrow created here");
                        state.localMoved[local] = true;
                        releaseBorrowOwner(state, local);
                    }
                }
                if (in.op == Op::Load) {
                    uint32_t local = 0;
                    if (localIndex(in, local) && local < state.localMoved.size() &&
                        state.localMoved[local])
                            bad(in, "use of moved local after del");
                }
                if (in.result != NO_VALUE && in.result < state.valueBorrows.size())
                    state.valueBorrows[in.result] = resultBorrow;

                if (in.op == Op::CaptureRef) {
                    uint32_t local = 0;
                    if (localIndex(in, local) && local < state.capturedLocals.size())
                        state.capturedLocals[local] = true;
                }

                if (in.op == Op::MakeClosure && resultBorrow.active) {
                    bad(in, "borrow captured by a closure; the referent may outlive its scope",
                        &resultBorrow.origin, "borrow created here");
                }

                if (in.op == Op::BucketPark && !in.args.empty()) {
                    const auto borrow = state.borrow(in.args.front());
                    if (borrow.active)
                        bad(in, "borrow cannot escape into bucket storage",
                            &borrow.origin, "borrow created here");
                }

                if (in.op == Op::EnvStore && !in.args.empty()) {
                    const auto borrow = state.borrow(in.args.front());
                    if (borrow.active)
                        bad(in, "borrow stored in a captured environment; the referent may outlive its scope",
                            &borrow.origin, "borrow created here");
                }

                if (in.op == Op::Store && !in.args.empty()) {
                    uint32_t local = 0;
                    const bool isLocalStore = localIndex(in, local);
                    if (isLocalStore && local < state.localBorrows.size()) {
                        if (const auto* borrow = borrowedLocal(state, local))
                            bad(in, "cannot mutate a local while it is borrowed",
                                &borrow->origin, "borrow created here");
                        if (local < state.capturedLocals.size() &&
                            state.capturedLocals[local] &&
                            state.borrow(in.args[0]).active) {
                            const auto origin = state.borrow(in.args[0]).origin;
                            bad(in, "borrow stored in a captured local; the referent may outlive its scope",
                                &origin, "borrow created here");
                        }
                        releaseBorrowOwner(state, local);
                        state.localBorrows[local] = state.borrow(in.args[0]);
                    }
                    if (isLocalStore && local < state.localMoved.size())
                        state.localMoved[local] = false;
                    if (!isLocalStore && state.borrow(in.args[0]).active) {
                        const auto origin = state.borrow(in.args[0]).origin;
                        bad(in, "borrow stored in a local; the referent may outlive its scope",
                            &origin, "borrow created here");
                    }
                }

                if (in.op == Op::DerefStore && in.args.size() >= 2) {
                    const auto borrow = state.borrow(in.args[0]);
                    if (borrow.active && !borrow.mutableBorrow)
                        bad(in, "cannot mutate through an immutable reference",
                            &borrow.origin, "immutable borrow created here");
                }

                if (in.op == Op::FieldStore && in.args.size() >= 2) {
                    std::unordered_set<Value> visiting;
                    PlaceKey target = placeKey(f, in.args[0], visiting);
                    if (target.local != UINT32_MAX) {
                        target.path += "." + in.opName;
                        if (const auto* borrow = borrowedPlace(state, target))
                            bad(in, "cannot mutate a local while it is borrowed",
                                &borrow->origin, "borrow created here");
                    } else {
                        const auto borrow = state.borrow(in.args[0]);
                        if (borrow.active)
                            bad(in, "cannot mutate through an immutable reference",
                                &borrow.origin, "borrow created here");
                    }
                    if (state.borrow(in.args[1]).active) {
                        const auto origin = state.borrow(in.args[1]).origin;
                        bad(in, "borrow stored in a field; the referent may outlive its scope",
                            &origin, "borrow created here");
                    }
                }

                if (in.op == Op::IndexStore && in.args.size() >= 3) {
                    std::unordered_set<Value> visiting;
                    PlaceKey target = placeKey(f, in.args[0], visiting);
                    const auto baseBorrow = state.borrow(in.args[0]);
                    if (target.local != UINT32_MAX) {
                        const std::string index = in.args.size() > 1
                            ? constantIndexName(f, in.args[1]) : std::string{};
                        target.path += index.empty() ? "[?]" : "[" + index + "]";
                        if (const auto* borrow = borrowedPlace(state, target))
                            bad(in, "cannot mutate a local while it is borrowed",
                                &borrow->origin, "borrow created here");
                    } else if (baseBorrow.active && !baseBorrow.mutableBorrow) {
                        bad(in, "cannot mutate through an immutable reference",
                            &baseBorrow.origin, "immutable borrow created here");
                    }
                    if (state.borrow(in.args[2]).active) {
                        const auto origin = state.borrow(in.args[2]).origin;
                        bad(in, "borrow stored in an indexed value; the referent may outlive its scope",
                            &origin, "borrow created here");
                    }
                }

                if (in.op == Op::Ret) {
                    for (Value v : in.args) {
                        if (state.borrow(v).active) {
                            const auto origin = state.borrow(v).origin;
                            bad(in, "borrow escapes through return", &origin,
                                "borrow created here");
                            break;
                        }
                    }
                }

                if (in.op == Op::Call || in.op == Op::CallIndirect) {
                    // `new T(...)` lowers as MakeStruct followed by a
                    // constructor Call. A weak field does not extend a
                    // borrowed stack place's lifetime, so diagnose a borrow
                    // entering that allocation at this actual boundary rather
                    // than reporting it as an opaque call escape.
                    bool heapConstructor = false;
                    if (in.op == Op::Call && !in.args.empty()) {
                        for (const Block& scan : f.blocks)
                            for (const Inst& candidate : scan.insts)
                                if (candidate.result == in.args[0] &&
                                    candidate.op == Op::MakeStruct)
                                    heapConstructor = true;
                    }
                    const Func* callee = nullptr;
                    if (in.calleeDecl != hir::NO_DECL) {
                        for (const Func& candidate : program.funcs)
                            if (candidate.decl == in.calleeDecl) {
                                callee = &candidate;
                                break;
                            }
                    }
                    for (size_t argIndex = 0; argIndex < in.args.size(); ++argIndex) {
                        Value v = in.args[argIndex];
                        if (heapConstructor && argIndex > 0 &&
                            state.borrow(v).active) {
                            const auto origin = state.borrow(v).origin;
                            bad(in, "borrow cannot escape into a heap allocation",
                                origin.line ? &origin : nullptr,
                                "borrow created here");
                            break;
                        }
                        // Direct calls carry the callee value in argument zero.
                        // A declared reference parameter is a scoped borrow
                        // boundary; arbitrary pointers and indirect calls remain
                        // conservative escape points.
                        const size_t paramIndex = argIndex == 0 ? 0 : argIndex - 1;
                        bool referenceParameter = false;
                        if (callee && argIndex > 0 &&
                            paramIndex < callee->sig.params.size()) {
                            const auto& param = callee->sig.params[paramIndex];
                            const bool returnsReference =
                                callee->sig.ret && callee->sig.ret->is(sema::TyK::Ref);
                            referenceParameter = param && param->is(sema::TyK::Ref) &&
                                                 !returnsReference &&
                                                 nonEscapingReferenceParameter(
                                                     *callee, paramIndex);
                        }
                        // A raw/reference-typed parameter is not automatically
                        // an escaping local borrow: it may be owned by the
                        // caller or come from an unsafe boundary. Reject only
                        // values whose provenance proves they borrow a local.
                        if (state.borrow(v).active && !referenceParameter) {
                            const auto origin = state.borrow(v).origin;
                            bad(in, "borrow passed to a call; strict mode requires an owned value",
                                origin.line ? &origin : nullptr,
                                "borrow created here");
                            break;
                        }
                    }
                }

                // End owners whose local slot and every derived borrow value
                // are dead after this instruction. `releaseBorrowOwner` keeps
                // aliases alive by checking the other local owners first.
                for (size_t local = 0; local < state.localBorrows.size(); ++local) {
                    if (!state.localBorrows[local].active ||
                        localAfter[id][instIndex].count(static_cast<uint32_t>(local)))
                        continue;
                    bool derivedValueLive = false;
                    for (Value value : valueAfter[id][instIndex]) {
                        const auto borrow = state.borrow(value);
                        if (borrow.active &&
                            borrow.sourceLocal == state.localBorrows[local].sourceLocal &&
                            borrow.sourcePath == state.localBorrows[local].sourcePath &&
                            borrow.origin.line == state.localBorrows[local].origin.line &&
                            borrow.origin.col == state.localBorrows[local].origin.col) {
                            derivedValueLive = true;
                            break;
                        }
                    }
                    if (!derivedValueLive) releaseBorrowOwner(state, local);
                }
            }

            // Propagate the inferred region state across the CFG. A join is a
            // may-analysis: if a borrow or move exists on any incoming path it
            // remains live, preventing an unsound path-sensitive acceptance.
            for (BlockId succ : block.succs) {
                if (succ >= n) continue;
                if (!entry[succ]) {
                    entry[succ] = state;
                    work.push_back(succ);
                } else if (merge(*entry[succ], state)) {
                    work.push_back(succ);
                }
            }
        }
    }
};

}  // namespace

std::vector<Violation> borrowCheck(const Program& p) {
    Checker checker{p, {}, {}};
    checker.run();
    return checker.violations;
}

}  // namespace kirn::mir
