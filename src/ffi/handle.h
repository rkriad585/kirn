#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace kirn::ffi {

struct FfiHandleEntry {
    void* pointer = nullptr;
    std::function<void(void*)> destructor;
    bool released = false;
};

class FfiHandleRegistry {
public:
    uint64_t add(void* pointer, std::function<void(void*)> destructor = {});
    void* get(uint64_t id) const;
    bool release(uint64_t id);
    size_t clear();

private:
    mutable std::mutex mutex_;
    uint64_t next_ = 1;
    std::unordered_map<uint64_t, FfiHandleEntry> entries_;
};

} // namespace kirn::ffi
