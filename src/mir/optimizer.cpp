#include "mir/optimizer.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kirn::mir {
namespace {

struct Constant {
    enum class Kind { Int, Float, Bool } kind;
    int64_t i = 0;
    double d = 0.0;
    bool b = false;
};

std::optional<Constant> parseConstant(const Inst& in) {
    if (in.op != Op::Const) return std::nullopt;
    if (in.opName == "bool:true") return Constant{Constant::Kind::Bool, 0, 0.0, true};
    if (in.opName == "bool:false") return Constant{Constant::Kind::Bool, 0, 0.0, false};
    if (in.opName.rfind("int:", 0) == 0) {
        const std::string text = in.opName.substr(4);
        char* end = nullptr;
        errno = 0;
        const long long value = std::strtoll(text.c_str(), &end, 10);
        if (errno == 0 && end && *end == '\0')
            return Constant{Constant::Kind::Int, static_cast<int64_t>(value), 0.0, false};
    }
    if (in.opName.rfind("float:", 0) == 0) {
        const std::string text = in.opName.substr(6);
        char* end = nullptr;
        errno = 0;
        const double value = std::strtod(text.c_str(), &end);
        if (errno == 0 && end && *end == '\0' && std::isfinite(value))
            return Constant{Constant::Kind::Float, 0, value, false};
    }
    return std::nullopt;
}

bool add(int64_t a, int64_t b, int64_t& out) { return !__builtin_add_overflow(a, b, &out); }
bool sub(int64_t a, int64_t b, int64_t& out) { return !__builtin_sub_overflow(a, b, &out); }
bool mul(int64_t a, int64_t b, int64_t& out) { return !__builtin_mul_overflow(a, b, &out); }

bool sameConstant(const Constant& a, const Constant& b) {
    if (a.kind != b.kind) return false;
    if (a.kind == Constant::Kind::Int) return a.i == b.i;
    if (a.kind == Constant::Kind::Float) return a.d == b.d;
    return a.b == b.b;
}

std::optional<Constant> unary(const std::string& op, const Constant& a) {
    if (op == "+") return a;
    if (op == "-") {
        if (a.kind == Constant::Kind::Int && a.i != std::numeric_limits<int64_t>::min())
            return Constant{Constant::Kind::Int, -a.i, 0.0, false};
        if (a.kind == Constant::Kind::Float) return Constant{Constant::Kind::Float, 0, -a.d, false};
    }
    if (op == "not" && a.kind == Constant::Kind::Bool)
        return Constant{Constant::Kind::Bool, 0, 0.0, !a.b};
    if (op == "~" && a.kind == Constant::Kind::Int)
        return Constant{Constant::Kind::Int, ~a.i, 0.0, false};
    return std::nullopt;
}

std::optional<Constant> binary(const std::string& op, const Constant& a,
                               const Constant& b) {
    if (a.kind == Constant::Kind::Int && b.kind == Constant::Kind::Int) {
        int64_t value = 0;
        if (op == "+" && add(a.i, b.i, value)) return Constant{Constant::Kind::Int, value, 0.0, false};
        if (op == "-" && sub(a.i, b.i, value)) return Constant{Constant::Kind::Int, value, 0.0, false};
        if (op == "*" && mul(a.i, b.i, value)) return Constant{Constant::Kind::Int, value, 0.0, false};
        if (op == "/" && b.i != 0 && !(a.i == std::numeric_limits<int64_t>::min() && b.i == -1))
            return Constant{Constant::Kind::Int, a.i / b.i, 0.0, false};
        if (op == "%" && b.i != 0 && !(a.i == std::numeric_limits<int64_t>::min() && b.i == -1))
            return Constant{Constant::Kind::Int, a.i % b.i, 0.0, false};
        if ((op == "<<" || op == ">>") && b.i >= 0 && b.i < 63) {
            value = op == "<<" ? static_cast<int64_t>(static_cast<uint64_t>(a.i) << b.i) : a.i >> b.i;
            return Constant{Constant::Kind::Int, value, 0.0, false};
        }
        if (op == "&") return Constant{Constant::Kind::Int, a.i & b.i, 0.0, false};
        if (op == "|") return Constant{Constant::Kind::Int, a.i | b.i, 0.0, false};
        if (op == "^") return Constant{Constant::Kind::Int, a.i ^ b.i, 0.0, false};
        if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
            bool result = op == "==" ? a.i == b.i : op == "!=" ? a.i != b.i
                         : op == "<" ? a.i < b.i : op == "<=" ? a.i <= b.i
                         : op == ">" ? a.i > b.i : a.i >= b.i;
            return Constant{Constant::Kind::Bool, 0, 0.0, result};
        }
    }
    if (a.kind == Constant::Kind::Float && b.kind == Constant::Kind::Float) {
        if (op == "/" && b.d == 0.0) return std::nullopt;
        double value = 0.0;
        if (op == "+") value = a.d + b.d;
        else if (op == "-") value = a.d - b.d;
        else if (op == "*") value = a.d * b.d;
        else if (op == "/") value = a.d / b.d;
        else if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
            bool result = op == "==" ? a.d == b.d : op == "!=" ? a.d != b.d
                         : op == "<" ? a.d < b.d : op == "<=" ? a.d <= b.d
                         : op == ">" ? a.d > b.d : a.d >= b.d;
            return Constant{Constant::Kind::Bool, 0, 0.0, result};
        } else return std::nullopt;
        if (std::isfinite(value)) return Constant{Constant::Kind::Float, 0, value, false};
    }
    if (a.kind == Constant::Kind::Bool && b.kind == Constant::Kind::Bool) {
        if (op == "and" || op == "&&") return Constant{Constant::Kind::Bool, 0, 0.0, a.b && b.b};
        if (op == "or" || op == "||") return Constant{Constant::Kind::Bool, 0, 0.0, a.b || b.b};
        if (op == "==") return Constant{Constant::Kind::Bool, 0, 0.0, a.b == b.b};
        if (op == "!=") return Constant{Constant::Kind::Bool, 0, 0.0, a.b != b.b};
    }
    return std::nullopt;
}

std::optional<Constant> evaluatePureFunction(const Func& f,
                                             const std::vector<Constant>& arguments) {
    if (f.blocks.size() != 1) return std::nullopt;
    std::vector<std::optional<Constant>> values(f.valueTypes.size());
    if (arguments.size() != f.paramValues.size()) return std::nullopt;
    for (size_t i = 0; i < arguments.size(); ++i) {
        Value parameter = f.paramValues[i];
        if (parameter >= values.size()) return std::nullopt;
        values[parameter] = arguments[i];
    }
    std::unordered_map<uint32_t, Constant> locals;
    for (const Inst& in : f.blocks.front().insts) {
        if (in.op == Op::Ret) {
            if (in.args.size() != 1 || in.args[0] >= values.size() || !values[in.args[0]])
                return std::nullopt;
            return values[in.args[0]];
        }
        if (in.op == Op::Alloca) continue;
        if (in.op == Op::Store && in.args.size() == 1 && in.args[0] < values.size() &&
            values[in.args[0]]) {
            char* end = nullptr;
            const unsigned long local = std::strtoul(in.opName.c_str(), &end, 10);
            if (!end || *end != '\0' || local >= f.localTypes.size()) return std::nullopt;
            locals[static_cast<uint32_t>(local)] = *values[in.args[0]];
            continue;
        }
        if (in.op == Op::Load && in.result != NO_VALUE) {
            char* end = nullptr;
            const unsigned long local = std::strtoul(in.opName.c_str(), &end, 10);
            auto it = (end && *end == '\0' && local < f.localTypes.size())
                    ? locals.find(static_cast<uint32_t>(local)) : locals.end();
            if (it == locals.end() || in.result >= values.size()) return std::nullopt;
            values[in.result] = it->second;
            continue;
        }
        std::optional<Constant> result;
        if (in.op == Op::Const) {
            result = parseConstant(in);
        } else if (in.op == Op::Unary && in.args.size() == 1 &&
                   in.args[0] < values.size() && values[in.args[0]]) {
            result = unary(in.opName, *values[in.args[0]]);
        } else if (in.op == Op::Binary && in.args.size() == 2 &&
                   in.args[0] < values.size() && in.args[1] < values.size() &&
                   values[in.args[0]] && values[in.args[1]]) {
            result = binary(in.opName, *values[in.args[0]], *values[in.args[1]]);
        } else {
            return std::nullopt;
        }
        if (!result || in.result == NO_VALUE || in.result >= values.size())
            return std::nullopt;
        values[in.result] = result;
    }
    return std::nullopt;
}

std::string spelling(const Constant& c) {
    if (c.kind == Constant::Kind::Bool) return c.b ? "bool:true" : "bool:false";
    if (c.kind == Constant::Kind::Int) return "int:" + std::to_string(c.i);
    return "float:" + std::to_string(c.d);
}

bool deadCodeEligible(Op op) {
    return op == Op::Const || op == Op::Unary || op == Op::Binary ||
           op == Op::Cast || op == Op::Phi;
}

size_t pruneUnreachableBlocks(Func& f) {
    if (f.blocks.empty()) return 0;
    f.rebuildSuccs();
    std::vector<bool> reachable(f.blocks.size(), false);
    std::vector<BlockId> work{0};
    reachable[0] = true;
    while (!work.empty()) {
        BlockId block = work.back();
        work.pop_back();
        for (BlockId succ : f.blocks[block].succs) {
            if (succ < reachable.size() && !reachable[succ]) {
                reachable[succ] = true;
                work.push_back(succ);
            }
        }
    }

    size_t changed = 0;
    for (size_t bi = 0; bi < f.blocks.size(); ++bi) {
        if (reachable[bi]) continue;
        if (f.blocks[bi].insts.size() == 1 &&
            f.blocks[bi].insts.front().op == Op::Unreachable) continue;
        Inst dead;
        dead.op = Op::Unreachable;
        if (!f.blocks[bi].insts.empty()) dead.span = f.blocks[bi].insts.front().span;
        f.blocks[bi].insts.clear();
        f.blocks[bi].insts.push_back(std::move(dead));
        ++changed;
    }
    if (!changed) return 0;

    f.rebuildSuccs();
    for (Block& block : f.blocks) {
        if (!reachable[block.id]) continue;
        const std::vector<BlockId> preds = f.predsOf(block.id);
        std::unordered_set<BlockId> livePreds(preds.begin(), preds.end());
        for (Inst& in : block.insts) {
            if (in.op != Op::Phi) break;
            in.incoming.erase(std::remove_if(in.incoming.begin(), in.incoming.end(),
                                             [&](const PhiIncoming& inc) {
                                                 return !livePreds.count(inc.pred);
                                             }),
                             in.incoming.end());
            if (in.incoming.size() == 1) {
                // A same-typed cast preserves the SSA result while making the
                // one remaining edge explicit. DCE can remove it if unused.
                Value value = in.incoming.front().val;
                in.op = Op::Cast;
                in.args = {value};
                in.argTypes = {value < f.valueTypes.size() ? f.valueTypes[value] : NO_VALUE};
                in.incoming.clear();
                ++changed;
            }
        }
    }
    return changed;
}

size_t eliminateDeadScalarCode(Func& f) {
    std::vector<std::vector<bool>> removed(f.blocks.size());
    std::vector<size_t> uses(f.valueTypes.size(), 0);
    for (size_t bi = 0; bi < f.blocks.size(); ++bi) {
        removed[bi].assign(f.blocks[bi].insts.size(), false);
        for (const Inst& in : f.blocks[bi].insts) {
            for (Value arg : in.args)
                if (arg < uses.size()) ++uses[arg];
            for (const auto& inc : in.incoming)
                if (inc.val < uses.size()) ++uses[inc.val];
        }
    }

    std::vector<std::pair<size_t, size_t>> queue;
    for (size_t bi = 0; bi < f.blocks.size(); ++bi)
        for (size_t ii = 0; ii < f.blocks[bi].insts.size(); ++ii) {
            const Inst& in = f.blocks[bi].insts[ii];
            if (in.result != NO_VALUE && in.result < uses.size() &&
                uses[in.result] == 0 && deadCodeEligible(in.op))
                queue.emplace_back(bi, ii);
        }

    size_t removedCount = 0;
    while (!queue.empty()) {
        auto [bi, ii] = queue.back();
        queue.pop_back();
        if (removed[bi][ii]) continue;
        Inst& in = f.blocks[bi].insts[ii];
        if (in.result == NO_VALUE || in.result >= uses.size() ||
            uses[in.result] != 0 || !deadCodeEligible(in.op)) continue;
        removed[bi][ii] = true;
        ++removedCount;
        for (Value arg : in.args) {
            if (arg >= uses.size() || uses[arg] == 0) continue;
            if (--uses[arg] == 0) {
                for (size_t db = 0; db < f.blocks.size(); ++db)
                    for (size_t di = 0; di < f.blocks[db].insts.size(); ++di)
                        if (f.blocks[db].insts[di].result == arg)
                            queue.emplace_back(db, di);
            }
        }
        for (const auto& inc : in.incoming) {
            if (inc.val >= uses.size() || uses[inc.val] == 0) continue;
            if (--uses[inc.val] == 0) {
                for (size_t db = 0; db < f.blocks.size(); ++db)
                    for (size_t di = 0; di < f.blocks[db].insts.size(); ++di)
                        if (f.blocks[db].insts[di].result == inc.val)
                            queue.emplace_back(db, di);
            }
        }
    }

    if (removedCount == 0) return 0;

    std::vector<Value> remap(f.valueTypes.size(), NO_VALUE);
    std::vector<bool> isParameter(f.valueTypes.size(), false);
    for (Value value : f.paramValues)
        if (value < isParameter.size()) isParameter[value] = true;
    std::vector<bool> retainedDef(f.valueTypes.size(), false);
    for (size_t bi = 0; bi < f.blocks.size(); ++bi)
        for (size_t ii = 0; ii < f.blocks[bi].insts.size(); ++ii) {
            const Inst& in = f.blocks[bi].insts[ii];
            if (!removed[bi][ii] && in.result != NO_VALUE &&
                in.result < retainedDef.size()) retainedDef[in.result] = true;
        }

    std::vector<Type> newTypes;
    std::vector<ast::Span> newSpans;
    for (Value old = 0; old < f.valueTypes.size(); ++old) {
        if (!isParameter[old] && !retainedDef[old]) continue;
        remap[old] = static_cast<Value>(newTypes.size());
        newTypes.push_back(f.valueTypes[old]);
        if (old < f.valueSpans.size()) newSpans.push_back(f.valueSpans[old]);
        else newSpans.push_back({});
    }

    auto rewrite = [&](Value old) -> Value {
        return old < remap.size() ? remap[old] : NO_VALUE;
    };
    for (size_t bi = 0; bi < f.blocks.size(); ++bi) {
        std::vector<Inst> kept;
        kept.reserve(f.blocks[bi].insts.size());
        for (size_t ii = 0; ii < f.blocks[bi].insts.size(); ++ii) {
            if (removed[bi][ii]) continue;
            Inst in = std::move(f.blocks[bi].insts[ii]);
            if (in.result != NO_VALUE) in.result = rewrite(in.result);
            for (Value& arg : in.args) arg = rewrite(arg);
            for (auto& inc : in.incoming) inc.val = rewrite(inc.val);
            kept.push_back(std::move(in));
        }
        f.blocks[bi].insts = std::move(kept);
    }
    for (Value& value : f.paramValues) value = rewrite(value);
    f.valueTypes = std::move(newTypes);
    f.valueSpans = std::move(newSpans);
    return removedCount;
}

bool commonExpression(const Inst& in) {
    return in.result != NO_VALUE &&
           (in.op == Op::Const || in.op == Op::Unary || in.op == Op::Binary ||
            in.op == Op::Cast);
}

std::string commonExpressionKey(const Inst& in) {
    std::string key = std::to_string(static_cast<unsigned>(in.op)) + ":" +
                      std::to_string(in.type) + ":" + in.opName;
    for (Value arg : in.args) key += ":" + std::to_string(arg);
    return key;
}

// Local value numbering for pure scalar expressions. Restricting the table to
// one block gives the same dominance guarantee as LLVM's local CSE without
// needing a second CFG analysis: the first expression dominates every later
// instruction in that block and its successors. Calls, stores, and memory
// reads are deliberately excluded; the existing liveness DCE then removes the
// now-unused duplicate definitions.
size_t eliminateCommonScalarExpressions(Func& f) {
    std::unordered_map<std::string, Value> available;
    std::vector<Value> replacement(f.valueTypes.size(), NO_VALUE);
    size_t changed = 0;
    for (Block& block : f.blocks) {
        available.clear();
        for (Inst& in : block.insts) {
            for (Value& arg : in.args)
                if (arg < replacement.size() && replacement[arg] != NO_VALUE)
                    arg = replacement[arg];
            for (auto& incoming : in.incoming)
                if (incoming.val < replacement.size() &&
                    replacement[incoming.val] != NO_VALUE)
                    incoming.val = replacement[incoming.val];
            if (!commonExpression(in)) continue;
            const std::string key = commonExpressionKey(in);
            auto [it, inserted] = available.emplace(key, in.result);
            if (!inserted && it->second != in.result) {
                replacement[in.result] = it->second;
                ++changed;
            }
        }
    }
    if (changed == 0) return 0;
    for (Block& block : f.blocks) {
        for (Inst& in : block.insts) {
            for (Value& arg : in.args)
                if (arg < replacement.size() && replacement[arg] != NO_VALUE)
                    arg = replacement[arg];
            for (auto& incoming : in.incoming)
                if (incoming.val < replacement.size() &&
                    replacement[incoming.val] != NO_VALUE)
                    incoming.val = replacement[incoming.val];
        }
    }
    return changed;
}

size_t simplifyIntegerIdentities(Func& f) {
    std::vector<std::optional<Constant>> constants(f.valueTypes.size());
    std::vector<Value> replacement(f.valueTypes.size(), NO_VALUE);
    size_t changed = 0;
    auto resolve = [&](Value value) {
        while (value < replacement.size() && replacement[value] != NO_VALUE &&
               replacement[value] != value)
            value = replacement[value];
        return value;
    };
    for (Block& block : f.blocks) {
        for (Inst& in : block.insts) {
            for (Value& arg : in.args) arg = resolve(arg);
            if (in.op == Op::Const && in.result < constants.size()) {
                constants[in.result] = parseConstant(in);
                continue;
            }
            if (in.op != Op::Binary || in.args.size() != 2 || in.result == NO_VALUE ||
                in.args[0] >= constants.size() || in.args[1] >= constants.size())
                continue;
            const auto left = constants[in.args[0]];
            const auto right = constants[in.args[1]];
            if (left && left->kind != Constant::Kind::Int) continue;
            if (right && right->kind != Constant::Kind::Int) continue;
            Value forwarded = NO_VALUE;
            if (right && right->i == 0 &&
                (in.opName == "+" || in.opName == "-" || in.opName == "|" ||
                 in.opName == "^" || in.opName == "<<" || in.opName == ">>"))
                forwarded = in.args[0];
            else if (right && right->i == 1 &&
                     (in.opName == "*" || in.opName == "/"))
                forwarded = in.args[0];
            else if (right && right->i == -1 && in.opName == "&")
                forwarded = in.args[0];
            else if (left && left->i == 0 && in.opName == "+")
                forwarded = in.args[1];
            else if (left && left->i == 1 && in.opName == "*")
                forwarded = in.args[1];
            if (forwarded == NO_VALUE) continue;
            replacement[in.result] = forwarded;
            ++changed;
        }
    }
    if (changed == 0) return 0;
    for (Block& block : f.blocks) {
        for (Inst& in : block.insts) {
            for (Value& arg : in.args) arg = resolve(arg);
            for (auto& incoming : in.incoming) incoming.val = resolve(incoming.val);
        }
    }
    return changed;
}

size_t inlinePureScalarCalls(Program& p) {
    std::unordered_map<hir::DeclId, const Func*> functions;
    for (const Func& f : p.funcs)
        if (f.decl != hir::NO_DECL) functions.emplace(f.decl, &f);

    size_t changed = 0;
    for (Func& caller : p.funcs) {
        for (Block& block : caller.blocks) {
            for (size_t index = 0; index < block.insts.size(); ++index) {
                Inst& call = block.insts[index];
                if (call.op != Op::Call || call.result == NO_VALUE ||
                    call.calleeDecl == hir::NO_DECL || call.args.empty()) continue;
                auto fit = functions.find(call.calleeDecl);
                if (fit == functions.end()) continue;
                const Func& callee = *fit->second;
                if (callee.blocks.size() != 1 ||
                    call.args.size() != callee.paramValues.size() + 1) continue;

                std::vector<Type> typeMap(callee.types.size(), NO_VALUE);
                std::function<Type(Type)> mapType = [&](Type type) -> Type {
                    if (type == NO_VALUE || type >= callee.types.size()) return type;
                    if (typeMap[type] != NO_VALUE) return typeMap[type];
                    TypeEntry entry = callee.types[type];
                    for (Type& arg : entry.args) arg = mapType(arg);
                    entry.inner = mapType(entry.inner);
                    Type mapped = caller.internType(entry);
                    typeMap[type] = mapped;
                    return mapped;
                };

                std::vector<Value> values(callee.valueTypes.size(), NO_VALUE);
                bool valid = true;
                for (size_t i = 0; i < callee.paramValues.size(); ++i) {
                    Value parameter = callee.paramValues[i];
                    if (parameter >= values.size()) { valid = false; break; }
                    values[parameter] = call.args[i + 1];
                }
                std::unordered_map<uint32_t, Value> locals;
                std::vector<Inst> cloned;
                Value result = NO_VALUE;
                for (const Inst& source : callee.blocks.front().insts) {
                    if (source.op == Op::Alloca) continue;
                    if (source.op == Op::Store && source.args.size() == 1) {
                        char* end = nullptr;
                        unsigned long local = std::strtoul(source.opName.c_str(), &end, 10);
                        if (!end || *end != '\0' || values[source.args[0]] == NO_VALUE) {
                            valid = false; break;
                        }
                        locals[static_cast<uint32_t>(local)] = values[source.args[0]];
                        continue;
                    }
                    if (source.op == Op::Load && source.result != NO_VALUE) {
                        char* end = nullptr;
                        unsigned long local = std::strtoul(source.opName.c_str(), &end, 10);
                        auto found = end && *end == '\0'
                            ? locals.find(static_cast<uint32_t>(local)) : locals.end();
                        if (found == locals.end() || source.result >= values.size()) {
                            valid = false; break;
                        }
                        values[source.result] = found->second;
                        continue;
                    }
                    if (source.op == Op::Ret) {
                        if (source.args.size() != 1 || source.args[0] >= values.size() ||
                            values[source.args[0]] == NO_VALUE) valid = false;
                        else result = values[source.args[0]];
                        break;
                    }
                    if (source.op != Op::Const && source.op != Op::Unary &&
                        source.op != Op::Binary && source.op != Op::Cast) {
                        valid = false; break;
                    }
                    Inst copy = source;
                    copy.args.clear();
                    copy.argTypes.clear();
                    for (Value operand : source.args) {
                        if (operand >= values.size() || values[operand] == NO_VALUE) {
                            valid = false; break;
                        }
                        copy.args.push_back(values[operand]);
                    }
                    if (!valid || source.result == NO_VALUE || source.result >= values.size()) {
                        valid = false; break;
                    }
                    copy.type = mapType(source.type);
                    for (Type type : source.argTypes) copy.argTypes.push_back(mapType(type));
                    copy.result = caller.newValue(copy.type, copy.span);
                    values[source.result] = copy.result;
                    cloned.push_back(std::move(copy));
                }
                if (!valid || result == NO_VALUE) continue;
                if (result == NO_VALUE) continue;
                // The cloned list is in source order; convert the original call
                // to a forwarding cast so all existing uses keep their SSA id.
                block.insts[index].op = Op::Cast;
                block.insts[index].args = {result};
                block.insts[index].argTypes = {caller.valueTypes[result]};
                block.insts[index].calleeDecl = hir::NO_DECL;
                block.insts.insert(block.insts.begin() + static_cast<std::ptrdiff_t>(index),
                                   std::make_move_iterator(cloned.begin()),
                                   std::make_move_iterator(cloned.end()));
                index += cloned.size();
                ++changed;
            }
        }
    }
    return changed;
}

bool licmSafeScalar(const Inst& in) {
    if (in.result == NO_VALUE) return false;
    if (in.op == Op::Const) return true;
    if (in.op != Op::Binary) return false;
    // These operations cannot divide by zero, overflow, or otherwise trap.
    return in.opName == "==" || in.opName == "!=" || in.opName == "<" ||
           in.opName == "<=" || in.opName == ">" || in.opName == ">=" ||
           in.opName == "&" || in.opName == "|" || in.opName == "^" ||
           in.opName == "and" || in.opName == "or" || in.opName == "&&" ||
           in.opName == "||";
}

size_t hoistLoopInvariantScalars(Func& f) {
    if (f.blocks.size() < 2) return 0;
    f.rebuildSuccs();
    const size_t blockCount = f.blocks.size();
    std::vector<std::vector<bool>> dominates(blockCount,
                                              std::vector<bool>(blockCount, true));
    dominates[0].assign(blockCount, false);
    dominates[0][0] = true;
    bool changed = true;
    while (changed) {
        changed = false;
        for (BlockId block = 1; block < blockCount; ++block) {
            const std::vector<BlockId> preds = f.predsOf(block);
            std::vector<bool> next(blockCount, true);
            if (preds.empty()) next.assign(blockCount, false);
            else for (BlockId pred : preds)
                for (size_t i = 0; i < blockCount; ++i)
                    next[i] = next[i] && dominates[pred][i];
            next[block] = true;
            if (next != dominates[block]) {
                dominates[block] = std::move(next);
                changed = true;
            }
        }
    }

    std::vector<BlockId> definition(f.valueTypes.size(), NO_BLOCK);
    for (const Block& block : f.blocks)
        for (const Inst& in : block.insts)
            if (in.result != NO_VALUE && in.result < definition.size())
                definition[in.result] = block.id;

    size_t total = 0;
    for (BlockId header = 1; header < blockCount; ++header) {
        std::vector<BlockId> backPreds;
        for (BlockId pred : f.predsOf(header))
            if (pred < blockCount && dominates[pred][header]) backPreds.push_back(pred);
        if (backPreds.empty()) continue;

        std::vector<bool> inLoop(blockCount, false);
        inLoop[header] = true;
        std::vector<BlockId> work;
        for (BlockId pred : backPreds) {
            if (!inLoop[pred]) { inLoop[pred] = true; work.push_back(pred); }
        }
        while (!work.empty()) {
            BlockId block = work.back();
            work.pop_back();
            for (BlockId pred : f.predsOf(block)) {
                if (!inLoop[pred]) { inLoop[pred] = true; work.push_back(pred); }
            }
        }

        BlockId preheader = NO_BLOCK;
        bool uniquePreheader = true;
        for (BlockId pred : f.predsOf(header)) {
            if (inLoop[pred]) continue;
            if (preheader != NO_BLOCK) { uniquePreheader = false; break; }
            preheader = pred;
        }
        if (!uniquePreheader || preheader == NO_BLOCK || f.blocks[preheader].insts.empty()) continue;

        std::vector<bool> hoisted(f.valueTypes.size(), false);
        std::vector<Inst> moved;
        bool progress = true;
        while (progress) {
            progress = false;
            for (BlockId block = 0; block < blockCount; ++block) {
                if (!inLoop[block]) continue;
                std::vector<Inst> kept;
                kept.reserve(f.blocks[block].insts.size());
                for (Inst& in : f.blocks[block].insts) {
                    bool invariant = licmSafeScalar(in);
                    for (Value arg : in.args) {
                        if (arg >= definition.size()) { invariant = false; break; }
                        BlockId def = definition[arg];
                        if (def != NO_BLOCK && inLoop[def] && !hoisted[arg]) {
                            invariant = false;
                            break;
                        }
                    }
                    if (invariant) {
                        hoisted[in.result] = true;
                        moved.push_back(std::move(in));
                        ++total;
                        progress = true;
                    } else {
                        kept.push_back(std::move(in));
                    }
                }
                f.blocks[block].insts = std::move(kept);
            }
        }
        if (moved.empty()) continue;
        auto& destination = f.blocks[preheader].insts;
        auto terminator = destination.end() - 1;
        destination.insert(terminator,
                          std::make_move_iterator(moved.begin()),
                          std::make_move_iterator(moved.end()));
    }
    return total;
}

}  // namespace

size_t markNonEscapingAllocations(Program& p) {
    size_t marked = 0;
    for (Func& f : p.funcs) {
        std::vector<std::vector<std::pair<const Inst*, size_t>>> uses(f.valueTypes.size());
        std::vector<bool> structMarkers(f.valueTypes.size(), false);
        for (const Block& block : f.blocks) {
            for (const Inst& in : block.insts) {
                if (in.op == Op::MakeStruct && in.result != NO_VALUE &&
                    in.result < structMarkers.size())
                    structMarkers[in.result] = true;
                for (size_t ai = 0; ai < in.args.size(); ++ai) {
                    if (in.args[ai] < uses.size()) uses[in.args[ai]].push_back({&in, ai});
                }
                for (const auto& inc : in.incoming) {
                    if (inc.val < uses.size()) uses[inc.val].push_back({&in, 0});
                }
            }
        }
        for (Block& block : f.blocks) {
            for (Inst& in : block.insts) {
                const bool directStruct = in.op == Op::MakeStruct;
                const bool structConstructor = in.op == Op::Call && !in.args.empty() &&
                    in.args[0] < structMarkers.size() && structMarkers[in.args[0]];
                if ((!directStruct && !structConstructor) || in.result == NO_VALUE ||
                    in.result >= uses.size() || in.stackAllocated) continue;
                std::unordered_set<Value> seen;
                std::function<std::pair<bool, bool>(Value)> escapes =
                    [&](Value value) -> std::pair<bool, bool> {
                    if (!seen.insert(value).second) return {false, false};
                    bool observed = false;
                    for (const auto& use : uses[value]) {
                        const Inst& user = *use.first;
                        if (user.op == Op::Field) {
                            observed = true;
                            // A nested aggregate field can carry the receiver
                            // beyond this function; scalar fields are local.
                            if (user.result < f.valueTypes.size() &&
                                f.valueTypes[user.result] < f.types.size()) {
                                const Ty kind = f.types[f.valueTypes[user.result]].kind;
                                if (kind == Ty::List || kind == Ty::Dict || kind == Ty::Set ||
                                    kind == Ty::Tuple || kind == Ty::Struct || kind == Ty::Enum)
                                    return {true, observed};
                            }
                            continue;
                        }
                        if (user.op == Op::FieldStore && use.second == 0) {
                            observed = true;
                            continue;
                        }
                        if (user.op == Op::Store && use.second == 0 && !user.opName.empty()) {
                            // A local store is safe only when every subsequent
                            // load of that same local remains a direct field use.
                            for (const Block& b : f.blocks) {
                                for (const Inst& candidate : b.insts) {
                                    if (candidate.op == Op::Load &&
                                        candidate.opName == user.opName &&
                                        candidate.result != NO_VALUE) {
                                        auto child = escapes(candidate.result);
                                        observed = observed || child.second;
                                        if (child.first) return {true, observed};
                                    }
                                }
                            }
                            continue;
                        }
                        return {true, observed};
                    }
                    return {false, observed};
                };
                const auto result = escapes(in.result);
                if (!result.first && result.second) {
                    in.stackAllocated = true;
                    ++marked;
                }
            }
        }
    }
    return marked;
}

size_t optimizeConstants(Program& p) {
    size_t changed = 0;
    std::unordered_map<hir::DeclId, const Func*> functions;
    for (const Func& f : p.funcs) {
        if (f.decl != hir::NO_DECL) functions.emplace(f.decl, &f);
    }
    for (Func& f : p.funcs) {
        std::vector<std::optional<Constant>> values(f.valueTypes.size());
        bool progress = false;
        do {
            progress = false;
            for (Block& block : f.blocks) {
                for (Inst& in : block.insts) {
                    if (in.op == Op::CondBr && in.args.size() == 1 &&
                        in.args[0] < values.size() && values[in.args[0]] &&
                        values[in.args[0]]->kind == Constant::Kind::Bool) {
                        const bool takeThen = values[in.args[0]]->b;
                        in.op = Op::Br;
                        in.succ = takeThen ? in.succ : in.elseSucc;
                        in.elseSucc = NO_BLOCK;
                        in.condBlock = NO_BLOCK;
                        in.args.clear();
                        in.argTypes.clear();
                        ++changed;
                        progress = true;
                        continue;
                    }
                    std::optional<Constant> result;
                    if (in.op == Op::Const) {
                        result = parseConstant(in);
                    } else if (in.op == Op::Phi && !in.incoming.empty()) {
                        const auto& first = in.incoming.front();
                        if (first.val < values.size() && values[first.val]) {
                            result = values[first.val];
                            for (size_t i = 1; i < in.incoming.size(); ++i) {
                                const auto& incoming = in.incoming[i];
                                if (incoming.val >= values.size() || !values[incoming.val] ||
                                    !sameConstant(*result, *values[incoming.val])) {
                                    result.reset();
                                    break;
                                }
                            }
                        }
                    } else if (in.op == Op::Unary && in.args.size() == 1 &&
                               in.args[0] < values.size() && values[in.args[0]]) {
                        result = unary(in.opName, *values[in.args[0]]);
                    } else if (in.op == Op::Binary && in.args.size() == 2 &&
                               in.args[0] < values.size() && in.args[1] < values.size() &&
                               values[in.args[0]] && values[in.args[1]]) {
                        result = binary(in.opName, *values[in.args[0]], *values[in.args[1]]);
                    } else if (in.op == Op::Call && in.calleeDecl != hir::NO_DECL) {
                        auto fit = functions.find(in.calleeDecl);
                        if (fit != functions.end() &&
                            in.args.size() == fit->second->paramValues.size() + 1) {
                            std::vector<Constant> arguments;
                            arguments.reserve(in.args.size() - 1);
                            bool known = true;
                            for (size_t i = 1; i < in.args.size(); ++i) {
                                if (in.args[i] >= values.size() || !values[in.args[i]]) {
                                    known = false;
                                    break;
                                }
                                arguments.push_back(*values[in.args[i]]);
                            }
                            if (known)
                                result = evaluatePureFunction(*fit->second, arguments);
                        }
                    }
                    if (!result || in.result == NO_VALUE || in.result >= values.size()) continue;
                    values[in.result] = result;
                    if (in.op == Op::Const) continue;
                    in.op = Op::Const;
                    in.args.clear();
                    in.argTypes.clear();
                    in.incoming.clear();
                    in.opName = spelling(*result);
                    ++changed;
                    progress = true;
                }
            }
        } while (progress);
        f.rebuildSuccs();
        changed += pruneUnreachableBlocks(f);
        changed += simplifyIntegerIdentities(f);
        changed += eliminateCommonScalarExpressions(f);
        changed += hoistLoopInvariantScalars(f);
        changed += eliminateDeadScalarCode(f);
    }
    changed += markNonEscapingAllocations(p);
    changed += inlinePureScalarCalls(p);
    return changed;
}

}  // namespace kirn::mir
