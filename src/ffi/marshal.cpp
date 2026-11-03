#include "ffi/ffi.h"

#include <stdexcept>

namespace kirn::ffi {

Kind kindForType(const ast::TypeP& type) {
    if (!type) return Kind::Int;
    if (type->kind == ast::TyKind::Pointer || type->kind == ast::TyKind::Ref)
        return Kind::CString;
    if (type->kind != ast::TyKind::Name) return Kind::Int;
    const std::string& n = type->name;
    if (n == "none" || n == "None" || n == "void") return Kind::Void;
    if (n == "Float" || n == "float" || n == "f32" || n == "f64" ||
        n == "Float32" || n == "Float64") return Kind::Float;
    if (n == "Bool" || n == "bool") return Kind::Bool;
    if (n == "Char" || n == "char" || n == "char8" || n == "char32") return Kind::Char;
    if (n == "Str" || n == "String" || n == "str" || n == "string") return Kind::CString;
    if (n == "bytes" || n == "Bytes") return Kind::Bytes;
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
    }
    return "unknown";
}

bool integerLike(Kind kind) {
    return kind == Kind::Int || kind == Kind::Bool || kind == Kind::Char ||
           kind == Kind::CString || kind == Kind::Bytes;
}

bool pointerLike(Kind kind) {
    return kind == Kind::CString || kind == Kind::Bytes;
}

namespace {

using I = int64_t;
using D = double;

I asInt(const interp::Value& v) {
    if (v.k == interp::VK::Int) return v.i;
    if (v.k == interp::VK::Bool) return v.b ? 1 : 0;
    if (v.k == interp::VK::Char) return static_cast<I>(v.ch);
    if (v.k == interp::VK::Ptr || v.k == interp::VK::Str ||
        v.k == interp::VK::Bytes) return reinterpret_cast<I>(v.s.c_str());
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
R callInteger(void* p, const std::vector<interp::Value>& args) {
    I a[6]{};
    for (size_t i = 0; i < args.size(); ++i) a[i] = asInt(args[i]);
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

interp::Value FfiFuncShim::invoke(const std::vector<interp::Value>& args) const {
    if (!address) throw std::runtime_error("foreign symbol '" + name + "' is not resolved");
    if (args.size() != signature.args.size())
        throw std::runtime_error("foreign function '" + name + "' expects " +
                                 std::to_string(signature.args.size()) + " argument(s)");
    bool ints = true, floats = true;
    for (Kind k : signature.args) {
        ints = ints && integerLike(k);
        floats = floats && k == Kind::Float;
    }
    if (!ints && !floats)
        throw std::runtime_error("foreign function '" + name + "' mixes unsupported C ABI argument classes");
    if (signature.ret == Kind::Void) {
        if (ints) callInteger<I>(address, args);
        else callFloat<D>(address, args);
        return interp::Value::none();
    }
    if (signature.ret == Kind::Float) {
        D out = ints ? static_cast<D>(callInteger<I>(address, args))
                     : callFloat<D>(address, args);
        return interp::Value::floating(out);
    }
    if (pointerLike(signature.ret)) {
        I out = ints ? callInteger<I>(address, args)
                     : static_cast<I>(callFloat<D>(address, args));
        const char* text = reinterpret_cast<const char*>(out);
        if (!text) return interp::Value::none();
        return signature.ret == Kind::Bytes ? interp::Value::bytes(std::string(text))
                                            : interp::Value::str(std::string(text));
    }
    if (signature.ret == Kind::Bool || signature.ret == Kind::Char || signature.ret == Kind::Int) {
        if (ints) return wrapReturn(callInteger<I>(address, args), signature.ret);
        return wrapReturn(static_cast<I>(callFloat<D>(address, args)), signature.ret);
    }
    throw std::runtime_error("unsupported foreign return type");
}

} // namespace kirn::ffi
