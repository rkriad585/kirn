#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast/ast.h"
#include "ffi/handle.h"
#include "interp/value.h"

namespace kirn::ffi {

class DynamicLibrary {
public:
    DynamicLibrary() = default;
    ~DynamicLibrary();
    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;
    DynamicLibrary(DynamicLibrary&& other) noexcept;
    DynamicLibrary& operator=(DynamicLibrary&& other) noexcept;

    bool open(const std::string& path, std::string& error);
    void close();
    void* symbol(const std::string& name, std::string& error) const;
    bool loaded() const { return handle_ != nullptr; }
    const std::string& path() const { return path_; }

private:
    void* handle_ = nullptr;
    std::string path_;
};

enum class Kind { Void, Int, Float, Bool, Char, CString, Bytes, Handle, IntArray,
                  Callback, PackedStruct };

struct PackedLayout {
    size_t size = 0;
    size_t alignment = 8;
    std::vector<Kind> fields;
};

struct Signature {
    std::vector<Kind> args;
    std::vector<std::shared_ptr<PackedLayout>> packedArgs;
    Kind ret = Kind::Void;
};

Kind kindForType(const ast::TypeP& type);
Signature signatureFor(const ast::Stmt& fn);
const char* kindName(Kind kind);
bool integerLike(Kind kind);
bool pointerLike(Kind kind);

void* registerCallback(std::function<interp::Value(int64_t, int64_t)> fn,
                       std::string& error);
void unregisterCallback(void* address);

struct FfiFuncShim {
    std::string name;
    void* address = nullptr;
    Signature signature;
    FfiHandleRegistry* handles = nullptr;
    std::function<interp::Value(std::vector<interp::Value>&)> callback;
    // Optional steady-state benchmark hook. It is used only by bench_call;
    // ordinary calls always use callback/invoke and retain full marshalling.
    std::function<interp::Value(const std::vector<interp::Value>&, int64_t)> batch;

    interp::Value invoke(std::vector<interp::Value>& args) const;
    interp::Value invokeScalar(std::vector<interp::Value>& args) const;
    bool scalarEligible() const;
    int64_t invokeScalarRaw(const std::vector<interp::Value>& args) const;
    int64_t invokeScalarRawValues(const int64_t* args, size_t count) const;
    int64_t invokeScalarRawBatch(const int64_t* args, size_t count,
                                 int64_t iterations) const;
};

struct FfiModule {
    std::string name;
    std::string source;
    DynamicLibrary library;
    std::unordered_map<std::string, FfiFuncShim> functions;
};

} // namespace kirn::ffi
