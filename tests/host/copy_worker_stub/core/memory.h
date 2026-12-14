#pragma once
#include <cstring>
#include "common/types.h"
namespace Core {
class MemoryManager {
public:
    void CopySparseMemory(VAddr addr, u8* dest, u64 size) {
        std::memcpy(dest, reinterpret_cast<const void*>(addr), size);
    }
};
} // namespace Core
