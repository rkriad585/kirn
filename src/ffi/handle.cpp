#include "ffi/handle.h"

#include <stdexcept>
#include <vector>

namespace kirn::ffi {

uint64_t FfiHandleRegistry::add(void* pointer,
                                std::function<void(void*)> destructor) {
    if (!pointer) throw std::runtime_error("cannot register a null FFI handle");
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t id = next_++;
    entries_.emplace(id, FfiHandleEntry{pointer, std::move(destructor), false});
    return id;
}

void* FfiHandleRegistry::get(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(id);
    if (it == entries_.end() || it->second.released) return nullptr;
    return it->second.pointer;
}

bool FfiHandleRegistry::release(uint64_t id) {
    std::function<void(void*)> destructor;
    void* pointer = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(id);
        if (it == entries_.end() || it->second.released) return false;
        it->second.released = true;
        pointer = it->second.pointer;
        destructor = std::move(it->second.destructor);
        entries_.erase(it);
    }
    if (destructor) destructor(pointer);
    return true;
}

size_t FfiHandleRegistry::clear() {
    std::vector<std::pair<void*, std::function<void(void*)>>> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending.reserve(entries_.size());
        for (auto& [id, entry] : entries_)
            if (!entry.released)
                pending.emplace_back(entry.pointer, std::move(entry.destructor));
        entries_.clear();
    }
    for (auto& [pointer, destructor] : pending)
        if (destructor) destructor(pointer);
    return pending.size();
}

} // namespace kirn::ffi
