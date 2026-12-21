// Guarded reads of guest memory, for code that follows pointers the game owns.
// (From daytona_recomp's src/dt_guest_mem.)

#pragma once

#include <cstdint>

namespace rl_guest_mem {

// Whether [ea, ea + size) is committed and readable in the guest's address space.
// The renderer calls this once a frame: what Readable has found readable is
// forgotten.
void NewFrame();

bool Readable(uint32_t ea, uint32_t size);

// The host address of guest address `ea`, or nullptr when the range is not readable.
const uint8_t* Resolve(const uint8_t* base, uint32_t ea, uint32_t size);

// The host address of guest address `ea`, with no check. The 0xE0000000 view
// sits one page higher in host memory than base + ea on Windows and macOS.
const uint8_t* HostPointerUnchecked(const uint8_t* base, uint32_t ea);

// A virtual address through which physical address `phys` can be read, or 0.
uint32_t PhysicalToVirtual(uint32_t phys, uint32_t size);

}  // namespace rl_guest_mem
