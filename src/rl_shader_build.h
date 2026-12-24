// SEGA Rally Online Arcade -- translating one of the game's shaders on the
// player's machine. See rl_shader_build.cpp.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rl_shader_build {

struct Element {
    uint8_t usage = 0, usage_index = 0;
    uint16_t instruction = 0, swizzle = 0xFFFF;
    uint16_t divisor = 1;   // the fetch reads record (vertex number / divisor); 0 = an index not understood
};

// What the renderer keeps for one shader: the same things an entry of
// rally_shaders.bin holds.
struct Built {
    // Bit 0: a vertex shader. Bit 1: bits 8-23 say which samplers it reads.
    // Bit 2: bits 24-30 say how many blocks of four float constants it reads.
    // Bit 4: a vertex shader that takes the vertex's number as an input.
    uint32_t flags = 0;
    uint32_t spec_mask = 0;
    std::vector<uint8_t> spirv;                                    // plain SPIR-V; empty when not asked for
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> dxil;   // one for each value of the switches
    std::vector<Element> elements;                                 // a vertex shader's inputs
};

// Whether shaders can be built here: the compiler's library (dxcompiler.dll beside the
// executable) is there and loads. Asked once. Enough for Vulkan.
bool Available();

#if defined(_WIN32)
// D3D12 takes signed shaders only. A compiler older than release 1.8.2505 needs dxil.dll
// beside the executable for that; from that release on it signs by itself and no dxil.dll
// is loaded, whether one is there or not.
struct Signing {
    bool works = false;         // a small shader was made and signed
    bool by_itself = false;     // the compiler is of a release that does without dxil.dll
    bool dxil_loaded = false;   // a dxil.dll is in the program all the same
    std::string version;        // of dxcompiler.dll
    std::string error;
};
Signing SignsDxil();
#endif

// Translates the container (the bytes the game hands to
// D3DDevice_CreateVertexShader / _CreatePixelShader) and compiles it: SPIR-V
// for Vulkan, DXIL for D3D12, or both. May be called from several threads at
// once. False with `error` set when the shader cannot be made.
bool Build(const uint8_t* container, size_t size, bool want_spirv, bool want_dxil, Built& out, std::string& error);

}  // namespace rl_shader_build
