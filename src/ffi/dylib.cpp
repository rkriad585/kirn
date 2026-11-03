#include "ffi/ffi.h"

#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace kirn::ffi {

DynamicLibrary::~DynamicLibrary() { close(); }

DynamicLibrary::DynamicLibrary(DynamicLibrary&& other) noexcept
    : handle_(other.handle_), path_(std::move(other.path_)) {
    other.handle_ = nullptr;
    other.path_.clear();
}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& other) noexcept {
    if (this == &other) return *this;
    close();
    handle_ = other.handle_;
    path_ = std::move(other.path_);
    other.handle_ = nullptr;
    other.path_.clear();
    return *this;
}

bool DynamicLibrary::open(const std::string& path, std::string& error) {
    close();
#ifdef _WIN32
    HMODULE h = ::LoadLibraryA(path.c_str());
    if (!h) {
        error = "LoadLibrary failed for '" + path + "'";
        return false;
    }
    handle_ = reinterpret_cast<void*>(h);
#else
    ::dlerror();
    handle_ = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle_) {
        const char* e = ::dlerror();
        error = e ? e : "dlopen failed";
        return false;
    }
#endif
    path_ = path;
    return true;
}

void DynamicLibrary::close() {
    if (!handle_) return;
#ifdef _WIN32
    ::FreeLibrary(reinterpret_cast<HMODULE>(handle_));
#else
    ::dlclose(handle_);
#endif
    handle_ = nullptr;
    path_.clear();
}

void* DynamicLibrary::symbol(const std::string& name, std::string& error) const {
    if (!handle_) {
        error = "library is not loaded";
        return nullptr;
    }
#ifdef _WIN32
    FARPROC p = ::GetProcAddress(reinterpret_cast<HMODULE>(handle_), name.c_str());
    if (!p) {
        error = "symbol '" + name + "' was not found";
        return nullptr;
    }
    return reinterpret_cast<void*>(p);
#else
    ::dlerror();
    void* p = ::dlsym(handle_, name.c_str());
    const char* e = ::dlerror();
    if (e || !p) {
        error = e ? e : "symbol '" + name + "' was not found";
        return nullptr;
    }
    return p;
#endif
}

} // namespace kirn::ffi
