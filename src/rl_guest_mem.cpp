// See rl_guest_mem.h.

#include "rl_guest_mem.h"

#include <atomic>

#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace rl_guest_mem {

// A range found readable is taken as readable for the rest of the frame: the
// check takes a lock in the SDK, and the renderer asks about the same few
// ranges (the device structure, the buffers of the draws) thousands of times
// a frame (3 percent of the frame thread, the profile of 2026-12-22).
std::atomic<uint32_t> g_frame{1};

void NewFrame() { g_frame.fetch_add(1, std::memory_order_relaxed); }

bool Readable(uint32_t ea, uint32_t size) {
    if (ea == 0 || size == 0) return false;
    if (size - 1 > UINT32_MAX - ea) return false;

    struct Memo {
        uint32_t ea = 0, size = 0, frame = 0;
    };
    thread_local Memo memos[256];
    const uint32_t frame = g_frame.load(std::memory_order_relaxed);
    Memo& memo = memos[((ea >> 4) ^ (ea >> 13) ^ size) & 255u];
    if (memo.frame == frame && memo.ea == ea && memo.size == size) return true;

    auto* memory = REX_KERNEL_MEMORY();
    if (memory == nullptr) return false;

    auto* heap = memory->LookupHeap(ea);
    if (heap == nullptr) return false;

    const auto access = heap->QueryRangeAccess(ea, ea + size - 1);
    const bool readable = (static_cast<uint32_t>(access) &
                           static_cast<uint32_t>(rex::memory::PageAccess::kReadOnly)) != 0;
    if (readable) memo = Memo{ea, size, frame};
    return readable;
}

uint32_t PhysicalToVirtual(uint32_t phys, uint32_t size) {
    if (phys >= 0x20000000u || size == 0) return 0;

    static constexpr uint32_t kAliases[] = {0xA0000000u, 0xC0000000u, 0xE0000000u, 0x80000000u};
    for (uint32_t alias : kAliases) {
        // In the 0xE0000000 view a virtual offset is one page below the physical address.
        if (alias == 0xE0000000u && phys < 0x1000u) continue;
        const uint32_t va = alias == 0xE0000000u ? (alias | (phys - 0x1000u)) : (alias | phys);
        if (!Readable(va, size)) continue;
        return va;
    }
    return 0;
}

const uint8_t* Resolve(const uint8_t* base, uint32_t ea, uint32_t size) {
    if (base == nullptr) return nullptr;
    if (!Readable(ea, size)) return nullptr;
    return HostPointerUnchecked(base, ea);
}

const uint8_t* HostPointerUnchecked(const uint8_t* base, uint32_t ea) {
    if (base == nullptr) return nullptr;
#if defined(_WIN32) || defined(__APPLE__)
    const uint32_t phys_offset = (ea >= 0xE0000000u) ? 0x1000u : 0u;
#else
    const uint32_t phys_offset = 0u;
#endif
    return base + ea + phys_offset;
}

}  // namespace rl_guest_mem
