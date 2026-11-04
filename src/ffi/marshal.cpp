#include "ffi/ffi.h"

#include <cstdlib>
#include <array>
#include <mutex>
#include <stdexcept>

namespace kirn::ffi {

Kind kindForType(const ast::TypeP& type) {
    if (!type) return Kind::Int;
    if ((type->kind == ast::TyKind::Pointer || type->kind == ast::TyKind::Ref) &&
        type->inner && type->inner->kind == ast::TyKind::Fn)
        return Kind::Callback;
    if (type->kind == ast::TyKind::Pointer || type->kind == ast::TyKind::Ref)
        return Kind::CString;
    if (type->kind == ast::TyKind::Fn) return Kind::Callback;
    if (type->kind != ast::TyKind::Name) return Kind::Int;
    const std::string& n = type->name;
    if ((n == "list" || n == "List" || n == "array" || n == "Array") &&
        (type->generics.empty() || type->generics.front()->name == "Int" ||
         type->generics.front()->name == "i64"))
        return Kind::IntArray;
    if (n == "none" || n == "None" || n == "void") return Kind::Void;
    if (n == "Float" || n == "float" || n == "f32" || n == "f64" ||
        n == "Float32" || n == "Float64") return Kind::Float;
    if (n == "Bool" || n == "bool") return Kind::Bool;
    if (n == "Char" || n == "char" || n == "char8" || n == "char32") return Kind::Char;
    if (n == "Str" || n == "String" || n == "str" || n == "string") return Kind::CString;
    if (n == "bytes" || n == "Bytes" || n == "bytearray" || n == "memoryview")
        return Kind::Bytes;
    if (n == "handle" || n == "FfiHandle") return Kind::Handle;
    return Kind::Int;
}

Signature signatureFor(const ast::Stmt& fn) {
    Signature sig;
    for (const auto& param : fn.params) sig.args.push_back(kindForType(param.type));
    sig.ret = kindForType(fn.ret);
    return sig;
}

const char* kindName(Kind kind) {
    switch (kind) {
        case Kind::Void: return "void";
        case Kind::Int: return "int";
        case Kind::Float: return "float";
        case Kind::Bool: return "bool";
        case Kind::Char: return "char";
        case Kind::CString: return "cstring";
        case Kind::Bytes: return "bytes";
        case Kind::Handle: return "handle";
        case Kind::IntArray: return "int-array";
        case Kind::Callback: return "callback";
        case Kind::PackedStruct: return "packed-struct";
    }
    return "unknown";
}

bool integerLike(Kind kind) {
    return kind == Kind::Int || kind == Kind::Bool || kind == Kind::Char ||
           kind == Kind::CString || kind == Kind::Bytes || kind == Kind::Handle ||
           kind == Kind::IntArray || kind == Kind::Callback ||
           kind == Kind::PackedStruct;
}

bool pointerLike(Kind kind) {
    return kind == Kind::CString || kind == Kind::Bytes;
}

namespace {

struct CallbackSlot {
    std::function<interp::Value(int64_t, int64_t)> fn;
    bool used = false;
};
std::array<CallbackSlot, 16> callbackSlots;
std::mutex callbackM;
thread_local int activeCallback = -1;

template <size_t N>
int64_t callbackThunk(int64_t a, int64_t b) {
    std::function<interp::Value(int64_t, int64_t)> fn;
    {
        std::lock_guard<std::mutex> lock(callbackM);
        if (!callbackSlots[N].used || !callbackSlots[N].fn || activeCallback != -1)
            return 0;
        fn = callbackSlots[N].fn;
    }
    activeCallback = static_cast<int>(N);
    try {
        interp::Value v = fn(a, b);
        activeCallback = -1;
        if (v.k == interp::VK::Int) return v.i;
        if (v.k == interp::VK::Bool) return v.b ? 1 : 0;
    } catch (...) {
        activeCallback = -1;
    }
    return 0;
}

using CallbackPtr = int64_t (*)(int64_t, int64_t);
constexpr std::array<CallbackPtr, 16> callbackThunks = {
    callbackThunk<0>, callbackThunk<1>, callbackThunk<2>, callbackThunk<3>,
    callbackThunk<4>, callbackThunk<5>, callbackThunk<6>, callbackThunk<7>,
    callbackThunk<8>, callbackThunk<9>, callbackThunk<10>, callbackThunk<11>,
    callbackThunk<12>, callbackThunk<13>, callbackThunk<14>, callbackThunk<15>
};

} // namespace

void* registerCallback(std::function<interp::Value(int64_t, int64_t)> fn,
                       std::string& error) {
    std::lock_guard<std::mutex> lock(callbackM);
    for (size_t i = 0; i < callbackSlots.size(); ++i) {
        if (!callbackSlots[i].used) {
            callbackSlots[i].fn = std::move(fn);
            callbackSlots[i].used = true;
            return reinterpret_cast<void*>(callbackThunks[i]);
        }
    }
    error = "callback registry is full (maximum 16 live callbacks)";
    return nullptr;
}

void unregisterCallback(void* address) {
    if (!address) return;
    std::lock_guard<std::mutex> lock(callbackM);
    for (size_t i = 0; i < callbackThunks.size(); ++i) {
        if (reinterpret_cast<void*>(callbackThunks[i]) == address) {
            callbackSlots[i].fn = {};
            callbackSlots[i].used = false;
            return;
        }
    }
}

namespace {

using I = int64_t;
using D = double;

I asInt(const interp::Value& v, FfiHandleRegistry* handles) {
    if (v.k == interp::VK::Int) return v.i;
    if (v.k == interp::VK::Bool) return v.b ? 1 : 0;
    if (v.k == interp::VK::Char) return static_cast<I>(v.ch);
    if (v.k == interp::VK::Ptr)
        return reinterpret_cast<I>(v.ffiRawPointer ? v.ffiRawPointer : v.s.c_str());
    if (v.k == interp::VK::Str || v.k == interp::VK::Bytes)
        return reinterpret_cast<I>(v.s.c_str());
    if (v.k == interp::VK::ByteArray && v.bstr)
        return reinterpret_cast<I>(v.bstr->data());
    if (v.k == interp::VK::View && v.bstr)
        return reinterpret_cast<I>(v.bstr->data() + v.voff);
    if (v.k == interp::VK::FfiHandle && handles) {
        void* p = handles->get(v.ffiHandle);
        if (!p) throw std::runtime_error("invalid or released FFI handle");
        return reinterpret_cast<I>(p);
    }
    throw std::runtime_error("expected an integer, boolean, character, or string pointer");
}

D asDouble(const interp::Value& v) {
    if (v.k == interp::VK::Float) return v.d;
    if (v.k == interp::VK::Int) return static_cast<D>(v.i);
    throw std::runtime_error("expected a floating-point value");
}

template <class R> R call0(void* p) { return reinterpret_cast<R (*)()>(p)(); }
template <class R> R call1(void* p, I a) { return reinterpret_cast<R (*)(I)>(p)(a); }
template <class R> R call2(void* p, I a, I b) { return reinterpret_cast<R (*)(I, I)>(p)(a, b); }
template <class R> R call3(void* p, I a, I b, I c) { return reinterpret_cast<R (*)(I, I, I)>(p)(a, b, c); }
template <class R> R call4(void* p, I a, I b, I c, I d) { return reinterpret_cast<R (*)(I, I, I, I)>(p)(a, b, c, d); }
template <class R> R call5(void* p, I a, I b, I c, I d, I e) { return reinterpret_cast<R (*)(I, I, I, I, I)>(p)(a, b, c, d, e); }
template <class R> R call6(void* p, I a, I b, I c, I d, I e, I f) { return reinterpret_cast<R (*)(I, I, I, I, I, I)>(p)(a, b, c, d, e, f); }

template <class R> R float0(void* p) { return reinterpret_cast<R (*)()>(p)(); }
template <class R> R float1(void* p, D a) { return reinterpret_cast<R (*)(D)>(p)(a); }
template <class R> R float2(void* p, D a, D b) { return reinterpret_cast<R (*)(D, D)>(p)(a, b); }
template <class R> R float3(void* p, D a, D b, D c) { return reinterpret_cast<R (*)(D, D, D)>(p)(a, b, c); }
template <class R> R float4(void* p, D a, D b, D c, D d) { return reinterpret_cast<R (*)(D, D, D, D)>(p)(a, b, c, d); }

template <class R>
R callInteger(void* p, const std::vector<interp::Value>& args, FfiHandleRegistry* handles) {
    I a[6]{};
    for (size_t i = 0; i < args.size(); ++i) a[i] = asInt(args[i], handles);
    switch (args.size()) {
        case 0: return call0<R>(p);
        case 1: return call1<R>(p, a[0]);
        case 2: return call2<R>(p, a[0], a[1]);
        case 3: return call3<R>(p, a[0], a[1], a[2]);
        case 4: return call4<R>(p, a[0], a[1], a[2], a[3]);
        case 5: return call5<R>(p, a[0], a[1], a[2], a[3], a[4]);
        case 6: return call6<R>(p, a[0], a[1], a[2], a[3], a[4], a[5]);
        default: throw std::runtime_error("C FFI supports at most six arguments");
    }
}

struct Packed8 { I a; };
struct Packed16 { I a; I b; };

I packedField(const interp::Value& value) {
    if (value.k == interp::VK::Int) return value.i;
    if (value.k == interp::VK::Bool) return value.b ? 1 : 0;
    if (value.k == interp::VK::Char) return static_cast<I>(value.ch);
    throw std::runtime_error("packed FFI structs currently require Int, Bool, or Char fields");
}

template <class R>
R callFloat(void* p, const std::vector<interp::Value>& args) {
    D a[4]{};
    for (size_t i = 0; i < args.size(); ++i) a[i] = asDouble(args[i]);
    switch (args.size()) {
        case 0: return float0<R>(p);
        case 1: return float1<R>(p, a[0]);
        case 2: return float2<R>(p, a[0], a[1]);
        case 3: return float3<R>(p, a[0], a[1], a[2]);
        case 4: return float4<R>(p, a[0], a[1], a[2], a[3]);
        default: throw std::runtime_error("C FFI supports at most four floating arguments");
    }
}

template <class R>
interp::Value wrapReturn(R value, Kind kind) {
    if (kind == Kind::Float) return interp::Value::floating(static_cast<double>(value));
    if (kind == Kind::Bool) return interp::Value::boolean(value != 0);
    if (kind == Kind::Char) return interp::Value::chr(static_cast<char32_t>(value));
    return interp::Value::integer(static_cast<int64_t>(value));
}

} // namespace

interp::Value FfiFuncShim::invoke(std::vector<interp::Value>& args) const {
    if (callback) return callback(args);
    if (!address) throw std::runtime_error("foreign symbol '" + name + "' is not resolved");
    if (args.size() != signature.args.size())
        throw std::runtime_error("foreign function '" + name + "' expects " +
                                 std::to_string(signature.args.size()) + " argument(s)");
    bool hasPacked = false;
    size_t packedIndex = 0;
    for (size_t i = 0; i < signature.args.size(); ++i) {
        if (signature.args[i] == Kind::PackedStruct) {
            hasPacked = true;
            packedIndex = i;
        }
    }
    if (hasPacked) {
        if (signature.args.size() != 1 || !signature.packedArgs[packedIndex] ||
            (args[packedIndex].k != interp::VK::Struct &&
             args[packedIndex].k != interp::VK::Heap))
            throw std::runtime_error("packed FFI currently supports one by-value struct argument");
        const auto& fields = args[packedIndex].k == interp::VK::Struct
            ? args[packedIndex].fields : args[packedIndex].heap->fields;
        const auto& layout = *signature.packedArgs[packedIndex];
        if (fields.size() != layout.fields.size() || (layout.size != 8 && layout.size != 16))
            throw std::runtime_error("unsupported packed FFI layout: expected one or two 8-byte scalar fields");
        I out = 0;
        if (layout.size == 8) {
            Packed8 value{packedField(fields[0].second)};
            out = reinterpret_cast<I (*)(Packed8)>(address)(value);
        } else {
            Packed16 value{packedField(fields[0].second), packedField(fields[1].second)};
            out = reinterpret_cast<I (*)(Packed16)>(address)(value);
        }
        if (signature.ret == Kind::Void) return interp::Value::none();
        if (signature.ret == Kind::Bool) return interp::Value::boolean(out != 0);
        return interp::Value::integer(out);
    }
    const std::vector<interp::Value>* callArgs = &args;
    std::vector<interp::Value> copiedArgs;
    std::vector<std::string> byteCopies;
    std::vector<std::vector<int64_t>> arrayCopies;
    std::vector<size_t> arrayIndices;
    arrayCopies.reserve(signature.args.size());
    for (size_t i = 0; i < signature.args.size(); ++i) {
        if (signature.args[i] != Kind::Bytes || args[i].k != interp::VK::Bytes) continue;
        byteCopies.push_back(args[i].s);
        if (callArgs == &args) {
            copiedArgs = args;
            callArgs = &copiedArgs;
        }
        copiedArgs[i] = interp::Value::str(byteCopies.back());
    }
    for (size_t i = 0; i < signature.args.size(); ++i) {
        if (signature.args[i] != Kind::IntArray) continue;
        if (args[i].k != interp::VK::List || !args[i].vec)
            throw std::runtime_error("foreign array argument '" + name + "' expects a list");
        arrayCopies.emplace_back();
        auto& copy = arrayCopies.back();
        copy.reserve(args[i].vec->size());
        for (const auto& item : *args[i].vec) {
            if (item.k != interp::VK::Int)
                throw std::runtime_error("foreign array argument '" + name + "' expects list[Int]");
            copy.push_back(item.i);
        }
        if (callArgs == &args) {
            copiedArgs = args;
            callArgs = &copiedArgs;
        }
        copiedArgs[i] = interp::Value::ffiPointer(copy.empty() ? nullptr : copy.data());
        arrayIndices.push_back(i);
    }
    auto finish = [&](interp::Value result) {
        size_t arrayNo = 0;
        for (size_t index : arrayIndices) {
            auto& target = *args[index].vec;
            const auto& copy = arrayCopies[arrayNo++];
            for (size_t j = 0; j < target.size() && j < copy.size(); ++j)
                target[j] = interp::Value::integer(copy[j]);
        }
        return result;
    };
    bool ints = true, floats = true;
    for (Kind k : signature.args) {
        ints = ints && integerLike(k);
        floats = floats && k == Kind::Float;
    }
    if (!ints && !floats)
        throw std::runtime_error("foreign function '" + name + "' mixes unsupported C ABI argument classes");
    if (signature.ret == Kind::Void) {
        if (ints) callInteger<I>(address, *callArgs, handles);
        else callFloat<D>(address, *callArgs);
        return finish(interp::Value::none());
    }
    if (signature.ret == Kind::Float) {
        D out = ints ? static_cast<D>(callInteger<I>(address, *callArgs, handles))
                     : callFloat<D>(address, *callArgs);
        return finish(interp::Value::floating(out));
    }
    if (pointerLike(signature.ret)) {
        I out = ints ? callInteger<I>(address, *callArgs, handles)
                     : static_cast<I>(callFloat<D>(address, *callArgs));
        const char* text = reinterpret_cast<const char*>(out);
        if (!text) return finish(interp::Value::none());
        return finish(signature.ret == Kind::Bytes ? interp::Value::bytes(std::string(text))
                                                   : interp::Value::str(std::string(text)));
    }
    if (signature.ret == Kind::Handle) {
        I out = ints ? callInteger<I>(address, *callArgs, handles)
                     : static_cast<I>(callFloat<D>(address, *callArgs));
        if (!handles || out == 0) return finish(interp::Value::none());
        return finish(interp::Value::ffiHandleV(
            handles->add(reinterpret_cast<void*>(out), [](void* pointer) {
                std::free(pointer);
            })));
    }
    if (signature.ret == Kind::Bool || signature.ret == Kind::Char || signature.ret == Kind::Int) {
        if (ints) return finish(wrapReturn(callInteger<I>(address, *callArgs, handles), signature.ret));
        return finish(wrapReturn(static_cast<I>(callFloat<D>(address, *callArgs)), signature.ret));
    }
    throw std::runtime_error("unsupported foreign return type");
}

interp::Value FfiFuncShim::invokeScalar(std::vector<interp::Value>& args) const {
    // This entry point is used only for the immutable scalar ABI subset. Keep
    // all richer signatures on invoke(), whose copy-back and lifetime rules
    // are part of the public FFI contract.
    if (callback || !address || args.size() != signature.args.size())
        return invoke(args);
    bool ints = true;
    for (Kind kind : signature.args)
        ints = ints && (kind == Kind::Int || kind == Kind::Bool || kind == Kind::Char);
    if (!ints || (signature.ret != Kind::Void && signature.ret != Kind::Int &&
                  signature.ret != Kind::Bool && signature.ret != Kind::Char))
        return invoke(args);
    if (signature.ret == Kind::Void) {
        callInteger<I>(address, args, handles);
        return interp::Value::none();
    }
    const I out = callInteger<I>(address, args, handles);
    return wrapReturn(out, signature.ret);
}

bool FfiFuncShim::scalarEligible() const {
    if (callback || !address) return false;
    for (Kind kind : signature.args) {
        if (kind != Kind::Int && kind != Kind::Bool && kind != Kind::Char)
            return false;
    }
    return signature.ret == Kind::Void || signature.ret == Kind::Int ||
           signature.ret == Kind::Bool || signature.ret == Kind::Char;
}

int64_t FfiFuncShim::invokeScalarRaw(
    const std::vector<interp::Value>& args) const {
    // Callers must check scalarEligible() once before entering a hot loop.
    if (!address || args.size() != signature.args.size())
        throw std::runtime_error("foreign scalar fast path is unavailable");
    auto raw = [](const interp::Value& value) -> I {
        if (value.k == interp::VK::Int) return value.i;
        if (value.k == interp::VK::Bool) return value.b ? 1 : 0;
        if (value.k == interp::VK::Char) return static_cast<I>(value.ch);
        throw std::runtime_error("foreign scalar fast path expects scalar values");
    };
    I values[6]{};
    for (size_t i = 0; i < args.size(); ++i) values[i] = raw(args[i]);
    return invokeScalarRawValues(values, args.size());
}

int64_t FfiFuncShim::invokeScalarRawValues(const int64_t* args, size_t count) const {
    if (!address || !args || count != signature.args.size())
        throw std::runtime_error("foreign scalar fast path is unavailable");
    switch (count) {
        case 0: return call0<I>(address);
        case 1: return call1<I>(address, args[0]);
        case 2: return call2<I>(address, args[0], args[1]);
        case 3: return call3<I>(address, args[0], args[1], args[2]);
        case 4: return call4<I>(address, args[0], args[1], args[2], args[3]);
        case 5: return call5<I>(address, args[0], args[1], args[2], args[3], args[4]);
        case 6: return call6<I>(address, args[0], args[1], args[2], args[3], args[4], args[5]);
        default: throw std::runtime_error("C FFI supports at most six arguments");
    }
}

int64_t FfiFuncShim::invokeScalarRawBatch(const int64_t* args, size_t count,
                                          int64_t iterations) const {
    if (!address || !args || count != signature.args.size() || iterations <= 0)
        throw std::runtime_error("foreign scalar fast path is unavailable");
    int64_t out = 0;
    switch (count) {
        case 0: {
            auto fn = reinterpret_cast<I (*)()>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn();
            break;
        }
        case 1: {
            auto fn = reinterpret_cast<I (*)(I)>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn(args[0]);
            break;
        }
        case 2: {
            auto fn = reinterpret_cast<I (*)(I, I)>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn(args[0], args[1]);
            break;
        }
        case 3: {
            auto fn = reinterpret_cast<I (*)(I, I, I)>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn(args[0], args[1], args[2]);
            break;
        }
        case 4: {
            auto fn = reinterpret_cast<I (*)(I, I, I, I)>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn(args[0], args[1], args[2], args[3]);
            break;
        }
        case 5: {
            auto fn = reinterpret_cast<I (*)(I, I, I, I, I)>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn(args[0], args[1], args[2], args[3], args[4]);
            break;
        }
        case 6: {
            auto fn = reinterpret_cast<I (*)(I, I, I, I, I, I)>(address);
            for (int64_t i = 0; i < iterations; ++i) out = fn(args[0], args[1], args[2], args[3], args[4], args[5]);
            break;
        }
        default: throw std::runtime_error("C FFI supports at most six arguments");
    }
    return out;
}

} // namespace kirn::ffi
