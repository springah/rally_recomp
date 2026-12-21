// The native renderer. See rl_plume.h.
//
// Built up in steps (docs/NOTES_native_renderer_plan.md). What is here so far:
//   - the device, the queue and a swap chain on the application's window;
//   - the game's shaders, translated ahead of time (scripts/build_shader_cache.py
//     writes rally_shaders.bin beside the executable) and looked up by the hash
//     of the container the game hands to CreateVertexShader / CreatePixelShader;
//   - draws made with DrawVerticesUP inside the game's tiling bracket (its main
//     pass), with the state read from the D3D device structure at the call:
//     shaders, vertex declaration, blend, depth, viewport, float constants and
//     the textures in the fetch constants;
//   - one frame target the size of the console's frame, copied to the window at
//     every Swap.
// Not here yet: draws from vertex and index buffers, render targets other than
// the main pass, resolves, the constants the game writes straight into the
// command stream, culling, scissor, stencil, mip levels, queries.
//
// The way plume is driven (which objects come from the queue, the semaphores a
// Vulkan acquire and present need, a swap chain that is born empty, the binding
// model of XenosRecomp's shaders) and the Xbox 360 decoding (texture tiling,
// fetch constants, blend and depth words) are taken from daytona_recomp's
// src/dt_plume.cpp, where each was established.

#include "rl_plume.h"

#include "rl_device.h"
#include "rl_guest_mem.h"
#include "rl_shadow.h"   // rl_d3d9_trace's lookups

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "plume_render_interface.h"
#include "plume_render_interface_builders.h"
#include "smolv.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace plume {
// Defined in plume_d3d12.cpp / plume_vulkan.cpp; plume declares neither in a
// public header.
extern std::unique_ptr<RenderInterface> CreateD3D12Interface();
extern std::unique_ptr<RenderInterface> CreateVulkanInterface();
}  // namespace plume

namespace rl_plume {
namespace {

namespace dev = rl_device;

constexpr plume::RenderFormat kColorFormat = plume::RenderFormat::B8G8R8A8_UNORM;
constexpr plume::RenderFormat kDepthFormat = plume::RenderFormat::D32_FLOAT;
// The console's frame. The game draws its main pass as three tiles of a
// 1280x256 surface; the device structure's viewport is that of the whole frame.
constexpr uint32_t kFrameW = 1280, kFrameH = 720;
// Sizes of the descriptor arrays the translated shaders declare.
constexpr uint32_t kTextureHeapSize = 4096;
constexpr uint32_t kSamplerHeapSize = 64;
constexpr uint64_t kArenaChunkBytes = 4u << 20;

constexpr uint32_t kSpecR11G11B10Normal = 1u << 0;
constexpr uint32_t kSpecAlphaTest = 1u << 1;

// ---------------------------------------------------------------- small helpers

uint32_t LoadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t LoadBE16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
float LoadBEFloat(const uint8_t* p) {
    const uint32_t v = LoadBE32(p);
    float f;
    std::memcpy(&f, &v, sizeof(f));
    return f;
}
uint64_t Fnv(const void* data, size_t size, uint64_t h = 1469598103934665603ull) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
bool GuestPtr(uint32_t ea) { return ea >= 0x10000u; }

// Things the renderer cannot do yet are said once each, so that a run's log is
// the list of what the next step has to add.
void SayOnce(const std::string& what) {
    static std::set<std::string> said;
    if (said.size() < 80 && said.insert(what).second) REXLOG_WARN("rl_plume: not done yet: {}", what);
}

// ---------------------------------------------------------------- state

std::atomic<bool> g_enabled{false};
std::mutex g_mutex;

bool g_init_attempted = false;
bool g_init_ok = false;
const char* g_backend = "none";
plume::RenderShaderFormat g_shader_format = plume::RenderShaderFormat::UNKNOWN;

std::unique_ptr<plume::RenderInterface> g_interface;
std::unique_ptr<plume::RenderDevice> g_device;
std::unique_ptr<plume::RenderCommandQueue> g_queue;
std::unique_ptr<plume::RenderCommandList> g_cmd;          // the frame
std::unique_ptr<plume::RenderCommandList> g_upload_cmd;   // texture uploads, run at once
std::unique_ptr<plume::RenderCommandFence> g_fence;
std::unique_ptr<plume::RenderCommandFence> g_upload_fence;
std::unique_ptr<plume::RenderCommandSemaphore> g_acquire_sem;
std::unique_ptr<plume::RenderCommandSemaphore> g_render_sem;
std::unique_ptr<plume::RenderSwapChain> g_swapchain;
std::vector<std::unique_ptr<plume::RenderFramebuffer>> g_backbuffer_fbs;
bool g_swapchain_warned = false;

#ifdef _WIN32
HWND g_window = nullptr;
#endif

// The frame target.
std::unique_ptr<plume::RenderTexture> g_color;
std::unique_ptr<plume::RenderTexture> g_depth;
std::unique_ptr<plume::RenderFramebuffer> g_frame_fb;
bool g_frame_open = false;   // g_cmd is between begin() and end()
bool g_in_tiling = false;    // between the game's BeginTiling and EndTiling

std::unique_ptr<plume::RenderPipelineLayout> g_pipeline_layout;
std::unique_ptr<plume::RenderDescriptorSet> g_texture_set;
std::unique_ptr<plume::RenderDescriptorSet> g_sampler_set;
bool g_resources_tried = false;
bool g_resources_ok = false;

uint64_t g_swaps = 0;
uint64_t g_presents = 0;

// What happened to the draws since the last report.
enum Outcome : uint32_t {
    kDrawn,
    kOutsideMainPass,
    kFromBuffers,
    kNoShaderObject,
    kNoTranslatedShader,
    kNoDeclaration,
    kVertexLayout,
    kTopology,
    kPipelineFailed,
    kNoMemory,
    kOutcomeCount
};
const char* const kOutcomeNames[kOutcomeCount] = {
    "drawn",
    "outside the main pass",
    "from vertex or index buffers",
    "no shader object",
    "shader not in rally_shaders.bin",
    "no vertex declaration",
    "vertex layout",
    "primitive type",
    "pipeline failed",
    "no memory",
};
uint64_t g_outcomes[kOutcomeCount] = {};

struct Indices {
    int swap = -1, draw_up = -1, draw = -1, draw_indexed = -1, clear_f = -1;
    int begin_tiling = -1, end_tiling = -1, create_decl = -1;
};
const Indices& Idx() {
    static const Indices x = [] {
        using rl_d3d9_trace::IndexOfName;
        Indices i;
        i.swap = IndexOfName("D3DDevice_Swap");
        i.draw_up = IndexOfName("D3DDevice_DrawVerticesUP");
        i.draw = IndexOfName("D3DDevice_DrawVertices");
        i.draw_indexed = IndexOfName("D3DDevice_DrawIndexedVertices");
        i.clear_f = IndexOfName("D3DDevice_ClearF");
        i.begin_tiling = IndexOfName("D3DDevice_BeginTiling");
        i.end_tiling = IndexOfName("D3DDevice_EndTiling");
        i.create_decl = IndexOfName("D3DDevice_CreateVertexDeclaration");
        return i;
    }();
    return x;
}

// ---------------------------------------------------------------- the shader file

#pragma pack(push, 1)
struct FileHeader {
    char magic[4];
    uint32_t version, entry_count, variant_count, element_count, spare[3];
};
struct FileEntry {
    uint64_t hash;
    uint32_t flags, spec_mask, spirv_offset, spirv_size, first_variant, variant_count, first_element, element_count;
};
struct FileVariant {
    uint32_t spec, dxil_offset, dxil_size;
};
struct FileElement {
    uint8_t usage, usage_index;
    uint16_t instruction, swizzle, spare;
};
#pragma pack(pop)
static_assert(sizeof(FileHeader) == 32 && sizeof(FileEntry) == 40 && sizeof(FileVariant) == 12 &&
              sizeof(FileElement) == 8);

std::vector<uint8_t> g_shader_file;
const FileEntry* g_file_entries = nullptr;
const FileVariant* g_file_variants = nullptr;
const FileElement* g_file_elements = nullptr;
std::unordered_map<uint64_t, const FileEntry*> g_entry_by_hash;

void LoadShaderFile() {
    const std::filesystem::path path = rex::filesystem::GetExecutableFolder() / "rally_shaders.bin";
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        REXLOG_WARN("rl_plume: {} is missing; nothing can be drawn. scripts/build_shader_cache.py makes it "
                    "from the shaders a run with RL_DUMP_SHADERS=1 writes.", path.string());
        return;
    }
    const std::streamsize size = in.tellg();
    in.seekg(0);
    g_shader_file.resize(size_t(size));
    in.read(reinterpret_cast<char*>(g_shader_file.data()), size);
    const auto* h = reinterpret_cast<const FileHeader*>(g_shader_file.data());
    const uint64_t tables = sizeof(FileHeader) + uint64_t(sizeof(FileEntry)) * (size >= 32 ? h->entry_count : 0) +
                            uint64_t(sizeof(FileVariant)) * (size >= 32 ? h->variant_count : 0) +
                            uint64_t(sizeof(FileElement)) * (size >= 32 ? h->element_count : 0);
    if (size < 32 || std::memcmp(h->magic, "RLSC", 4) != 0 || h->version != 1 || tables > uint64_t(size)) {
        REXLOG_WARN("rl_plume: {} is not a shader file this build reads", path.string());
        g_shader_file.clear();
        return;
    }
    g_file_entries = reinterpret_cast<const FileEntry*>(g_shader_file.data() + sizeof(FileHeader));
    g_file_variants = reinterpret_cast<const FileVariant*>(g_file_entries + h->entry_count);
    g_file_elements = reinterpret_cast<const FileElement*>(g_file_variants + h->variant_count);
    for (uint32_t i = 0; i < h->entry_count; ++i) g_entry_by_hash[g_file_entries[i].hash] = &g_file_entries[i];
    REXLOG_WARN("rl_plume: {} translated shaders loaded ({} KB)", h->entry_count, size / 1024);
}

struct HostShader {
    std::unique_ptr<plume::RenderShader> shader;
    std::vector<uint8_t> spirv;   // plume's Vulkan backend keeps the pointer
};
// (container hash, spec constants compiled in) -> shader. For SPIR-V the second
// is always 0: Vulkan takes the spec constants when the pipeline is made.
std::map<std::pair<uint64_t, uint32_t>, HostShader> g_host_shaders;

plume::RenderShader* GetShader(const FileEntry& e, uint32_t spec) {
    const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
    const uint32_t key_spec = spirv ? 0u : (spec & e.spec_mask);
    const auto key = std::make_pair(e.hash, key_spec);
    auto it = g_host_shaders.find(key);
    if (it != g_host_shaders.end()) return it->second.shader.get();

    HostShader made;
    const uint8_t* data = nullptr;
    uint64_t size = 0;
    if (spirv) {
        const uint8_t* smol = g_shader_file.data() + e.spirv_offset;
        const size_t decoded = smolv::GetDecodedBufferSize(smol, e.spirv_size);
        made.spirv.resize(decoded);
        if (decoded != 0 && smolv::Decode(smol, e.spirv_size, made.spirv.data(), decoded)) {
            data = made.spirv.data();
            size = decoded;
        }
    } else {
        for (uint32_t i = 0; i < e.variant_count; ++i) {
            const FileVariant& v = g_file_variants[e.first_variant + i];
            if (v.spec == key_spec) {
                data = g_shader_file.data() + v.dxil_offset;
                size = v.dxil_size;
            }
        }
    }
    if (data != nullptr) made.shader = g_device->createShader(data, size, "main", g_shader_format);
    if (made.shader == nullptr) {
        REXLOG_WARN("rl_plume: shader {:016x} (spec {}) could not be created", e.hash, key_spec);
    }
    return g_host_shaders.emplace(key, std::move(made)).first->second.shader.get();
}

// ---------------------------------------------------------------- vertex declarations

// One element of a D3DVERTEXELEMENT9 list, as the game passed it to
// CreateVertexDeclaration. `type` is the Xbox 360 D3DDECLTYPE word: the GPU's
// vertex format in bits 0-5, the endian swap in 6-7, signed in 8, integer (not
// fraction) in 9, and a component order in 10-21.
struct DeclElement {
    uint16_t stream = 0, offset = 0;
    uint32_t type = 0;
    uint8_t usage = 0, usage_index = 0;
};
struct Decl {
    std::vector<DeclElement> elements;
    uint64_t content_hash = 0;
};
std::unordered_map<uint32_t, Decl> g_decls;   // by the address of the declaration object
thread_local Decl t_pending_decl;
thread_local bool t_pending_decl_valid = false;

void ReadDeclElements(uint32_t elements_ea, const uint8_t* base) {
    t_pending_decl = Decl();
    t_pending_decl_valid = false;
    if (!GuestPtr(elements_ea)) return;
    // { WORD Stream; WORD Offset; DWORD Type; BYTE Method; BYTE Usage; BYTE UsageIndex; } in 12 bytes,
    // ended by an element with stream 0xFF.
    for (uint32_t i = 0; i < 64; ++i) {
        const uint8_t* p = rl_guest_mem::Resolve(base, elements_ea + 12 * i, 12);
        if (p == nullptr) return;
        DeclElement e;
        e.stream = LoadBE16(p);
        e.offset = LoadBE16(p + 2);
        e.type = LoadBE32(p + 4);
        e.usage = p[9];
        e.usage_index = p[10];
        if (e.stream == 0xFF) break;
        t_pending_decl.elements.push_back(e);
    }
    uint64_t h = 1469598103934665603ull;
    for (const DeclElement& e : t_pending_decl.elements) {
        const uint32_t words[3] = {uint32_t(e.stream) << 16 | e.offset, e.type, uint32_t(e.usage) << 8 | e.usage_index};
        h = Fnv(words, sizeof(words), h);
    }
    t_pending_decl.content_hash = h;
    t_pending_decl_valid = true;
}

uint32_t VertexFormatBytes(uint32_t gpu_format) {
    switch (gpu_format) {
        case 6: case 7: case 16: case 17: case 25: case 31: case 33: case 36: return 4;
        case 26: case 32: case 34: case 37: return 8;
        case 57: return 12;
        case 35: case 38: return 16;
        default: return 0;
    }
}

// The host format for a declaration type, or UNKNOWN. The bytes handed to the
// GPU are the guest's with the type's endian swap applied, so a component
// order that is not memory order has to be a format: D3DCOLOR is the one case
// so far (the swapped dword read as B8G8R8A8 is the order its swizzle asks for).
plume::RenderFormat HostVertexFormat(uint32_t type) {
    using F = plume::RenderFormat;
    const uint32_t format = type & 0x3F;
    const bool is_signed = ((type >> 8) & 1) != 0;
    const bool integer = ((type >> 9) & 1) != 0;
    const uint32_t swizzle = (type >> 10) & 0xFFF;
    constexpr uint32_t kSwizzleARGB = 2u | (1u << 3) | (0u << 6) | (3u << 9);
    constexpr uint32_t kSwizzleABGR = 0u | (1u << 3) | (2u << 6) | (3u << 9);
    switch (format) {
        case 36: return F::R32_FLOAT;
        case 37: return F::R32G32_FLOAT;
        case 57: return F::R32G32B32_FLOAT;
        case 38: return F::R32G32B32A32_FLOAT;
        case 31: return F::R16G16_FLOAT;
        case 32: return F::R16G16B16A16_FLOAT;
        case 6:
            // An integer format read into a float register needs converting on
            // the CPU; only the fraction forms are done.
            if (integer || is_signed) return F::UNKNOWN;
            if (swizzle == kSwizzleARGB) return F::B8G8R8A8_UNORM;
            if (swizzle == kSwizzleABGR) return F::R8G8B8A8_UNORM;
            return F::UNKNOWN;
        case 25:
            if (integer) return F::UNKNOWN;
            return is_signed ? F::R16G16_SNORM : F::R16G16_UNORM;
        case 26:
            if (integer) return F::UNKNOWN;
            return is_signed ? F::R16G16B16A16_SNORM : F::R16G16B16A16_UNORM;
        default: return F::UNKNOWN;
    }
}

const char* SemanticName(uint8_t usage) {
    switch (usage) {
        case 0: return "POSITION";
        case 1: return "BLENDWEIGHT";
        case 2: return "BLENDINDICES";
        case 3: return "NORMAL";
        case 4: return "PSIZE";
        case 5: return "TEXCOORD";
        case 6: return "TANGENT";
        case 7: return "BINORMAL";
        case 10: return "COLOR";
        case 12: return "DEPTH";
        default: return "TEXCOORD";
    }
}

// The locations XenosRecomp gives its vertex inputs in SPIR-V.
uint32_t VulkanLocation(uint8_t usage, uint8_t index) {
    switch (usage) {
        case 0: return index == 0 ? 0u : 15u;
        case 3: return 1;
        case 6: return 2;
        case 7: return 3;
        case 5: return index < 4 ? 4u + index : 12u + (index - 4u);
        case 10: return index == 0 ? 8u : 11u;
        case 2: return 9;
        case 1: return 10;
        case 12: return 16;
        default: return 0;
    }
}

// ---------------------------------------------------------------- register words

plume::RenderBlend ToRenderBlend(uint32_t f) {
    using B = plume::RenderBlend;
    switch (f) {
        case 0: return B::ZERO;
        case 1: return B::ONE;
        case 4: return B::SRC_COLOR;
        case 5: return B::INV_SRC_COLOR;
        case 6: return B::SRC_ALPHA;
        case 7: return B::INV_SRC_ALPHA;
        case 8: return B::DEST_COLOR;
        case 9: return B::INV_DEST_COLOR;
        case 10: return B::DEST_ALPHA;
        case 11: return B::INV_DEST_ALPHA;
        case 12: return B::BLEND_FACTOR;
        case 13: return B::INV_BLEND_FACTOR;
        case 14: return B::BLEND_FACTOR;
        case 15: return B::INV_BLEND_FACTOR;
        case 16: return B::SRC_ALPHA_SAT;
        default: return B::ONE;
    }
}

plume::RenderBlendOperation ToRenderBlendOp(uint32_t op) {
    using O = plume::RenderBlendOperation;
    switch (op) {
        case 1: return O::SUBTRACT;
        case 2: return O::MIN;
        case 3: return O::MAX;
        case 4: return O::REV_SUBTRACT;
        default: return O::ADD;
    }
}

// RB_BLENDCONTROL and the colour write mask of target 0.
plume::RenderBlendDesc BlendDescFromControl(uint32_t bc, uint8_t write_mask) {
    const uint32_t csrc = bc & 0x1F, cop = (bc >> 5) & 0x7, cdst = (bc >> 8) & 0x1F;
    const uint32_t asrc = (bc >> 16) & 0x1F, aop = (bc >> 21) & 0x7, adst = (bc >> 24) & 0x1F;
    plume::RenderBlendDesc d;
    d.srcBlend = ToRenderBlend(csrc);
    d.blendOp = ToRenderBlendOp(cop);
    d.dstBlend = ToRenderBlend(cdst);
    d.srcBlendAlpha = ToRenderBlend(asrc);
    d.blendOpAlpha = ToRenderBlendOp(aop);
    d.dstBlendAlpha = ToRenderBlend(adst);
    d.blendEnabled = !(csrc == 1 && cop == 0 && cdst == 0 && asrc == 1 && aop == 0 && adst == 0);
    d.renderTargetWriteMask = write_mask;
    return d;
}

plume::RenderComparisonFunction ToComparisonFunc(uint32_t f) {
    using C = plume::RenderComparisonFunction;
    switch (f & 7u) {
        case 0: return C::NEVER;
        case 1: return C::LESS;
        case 2: return C::EQUAL;
        case 3: return C::LESS_EQUAL;
        case 4: return C::GREATER;
        case 5: return C::NOT_EQUAL;
        case 6: return C::GREATER_EQUAL;
        default: return C::ALWAYS;
    }
}

// RB_DEPTHCONTROL: z enable in bit 1, z write in bit 2, the comparison in bits 4-6.
void ApplyDepthControl(plume::RenderGraphicsPipelineDesc& desc, uint32_t depth_control) {
    const bool z_enable = ((depth_control >> 1) & 1) != 0;
    const bool z_write = z_enable && ((depth_control >> 2) & 1) != 0;
    const uint32_t zfunc = z_enable ? ((depth_control >> 4) & 7) : 7u;
    desc.depthFunction = ToComparisonFunc(zfunc);
    desc.depthWriteEnabled = z_write;
    desc.depthEnabled = (zfunc != 7u) || z_write;
}

// ---------------------------------------------------------------- bring-up

bool InitLocked() {
    if (g_init_attempted) return g_init_ok;
    g_init_attempted = true;

#ifdef _WIN32
    // RL_PLUME_BACKEND=vulkan: a test switch, to run the path a Steam Deck uses
    // on a Windows PC.
    const char* backend_opt = std::getenv("RL_PLUME_BACKEND");
    if (backend_opt == nullptr || std::string_view(backend_opt) != "vulkan") {
        g_interface = plume::CreateD3D12Interface();
        g_backend = "D3D12";
    }
#endif
    if (g_interface == nullptr) {
        g_interface = plume::CreateVulkanInterface();
        g_backend = "Vulkan";
    }
    if (g_interface == nullptr) {
        REXLOG_WARN("rl_plume: no render interface could be created");
        return false;
    }
    g_device = g_interface->createDevice();
    if (g_device == nullptr) {
        REXLOG_WARN("rl_plume: {} interface created but createDevice() failed", g_backend);
        g_interface.reset();
        return false;
    }
    g_shader_format = g_interface->getCapabilities().shaderFormat;
    const auto& desc = g_device->getDescription();
    REXLOG_WARN("rl_plume: {} device ready: \"{}\", shader format {}", g_backend, desc.name,
                static_cast<uint32_t>(g_shader_format));
    if (g_shader_format != plume::RenderShaderFormat::DXIL && g_shader_format != plume::RenderShaderFormat::SPIRV) {
        REXLOG_WARN("rl_plume: the shader file holds DXIL and SPIR-V only");
        return false;
    }

    g_queue = g_device->createCommandQueue(plume::RenderCommandListType::DIRECT);
    // Command lists come from the queue they will run on, not the device.
    g_cmd = g_queue != nullptr ? g_queue->createCommandList() : nullptr;
    g_upload_cmd = g_queue != nullptr ? g_queue->createCommandList() : nullptr;
    g_fence = g_device->createCommandFence();
    g_upload_fence = g_device->createCommandFence();
    if (g_queue == nullptr || g_cmd == nullptr || g_upload_cmd == nullptr || g_fence == nullptr ||
        g_upload_fence == nullptr) {
        REXLOG_WARN("rl_plume: frame set-up failed");
        return false;
    }
    LoadShaderFile();
    g_init_ok = true;
    return true;
}

void RebuildBackbufferTargets() {
    g_backbuffer_fbs.clear();
    if (g_swapchain == nullptr) return;
    const uint32_t n = g_swapchain->getTextureCount();
    g_backbuffer_fbs.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        const plume::RenderTexture* tex = g_swapchain->getTexture(i);
        plume::RenderFramebufferDesc fb(&tex, 1, nullptr);
        g_backbuffer_fbs.push_back(g_device->createFramebuffer(fb));
    }
}

bool EnsureSwapchain() {
    if (g_swapchain != nullptr) {
        if (!g_swapchain->needsResize()) return true;
        // Nothing is still executing against the old images: every frame waits
        // for its fence before the present.
        g_backbuffer_fbs.clear();
        g_swapchain->resize();
        RebuildBackbufferTargets();
        REXLOG_WARN("rl_plume: swap chain resized to {}x{}", g_swapchain->getWidth(), g_swapchain->getHeight());
        return !g_swapchain->needsResize();
    }
#ifdef _WIN32
    if (g_window == nullptr) return false;
    // Two images, no present wait, frame latency 2 (at least 1: the swap chain
    // is made with the waitable-object flag).
    plume::RenderSwapChainDesc sc(g_window, kColorFormat, 2, false, 2);
    auto chain = g_queue->createSwapChain(sc);
    if (chain != nullptr) chain->setVsyncEnabled(false);
    // A Vulkan swap chain is born empty; its images appear on the first resize.
    if (chain != nullptr && chain->isEmpty()) chain->resize();
    if (chain == nullptr || chain->isEmpty()) {
        if (!g_swapchain_warned) {
            g_swapchain_warned = true;
            REXLOG_WARN("rl_plume: no swap chain yet ({}); trying again at the next frame",
                        chain == nullptr ? "the surface could not be created" : "the window has no size");
        }
        return false;
    }
    g_swapchain = std::move(chain);
    // A Vulkan acquire needs a semaphore to signal, and its present must wait
    // for the submit that wrote the image. One pair is enough: every acquire,
    // submit and present runs in turn on one queue.
    g_acquire_sem = g_device->createCommandSemaphore();
    g_render_sem = g_device->createCommandSemaphore();
    RebuildBackbufferTargets();
    REXLOG_WARN("rl_plume: swap chain ready: {}x{}, {} images", g_swapchain->getWidth(), g_swapchain->getHeight(),
                g_swapchain->getTextureCount());
    return true;
#else
    return false;
#endif
}

// ---------------------------------------------------------------- per-frame uploads

// Vertex data and constant buffers of a frame come from one mapped buffer,
// handed out in order and started again after the frame has run.
struct ArenaChunk {
    std::unique_ptr<plume::RenderBuffer> buffer;
    uint8_t* mapped = nullptr;
    uint64_t size = 0;
};
struct UploadSpan {
    plume::RenderBuffer* buffer = nullptr;
    uint64_t offset = 0;
    uint8_t* cpu = nullptr;
    explicit operator bool() const { return cpu != nullptr; }
};
std::vector<ArenaChunk> g_arena_chunks;
size_t g_arena_chunk = 0;
uint64_t g_arena_used = 0;

UploadSpan ArenaTake(uint64_t bytes, uint64_t align) {
    UploadSpan out;
    if (bytes == 0) return out;
    for (;;) {
        if (g_arena_chunk < g_arena_chunks.size()) {
            ArenaChunk& c = g_arena_chunks[g_arena_chunk];
            const uint64_t at = (g_arena_used + align - 1) & ~(align - 1);
            if (at + bytes <= c.size) {
                g_arena_used = at + bytes;
                out.buffer = c.buffer.get();
                out.offset = at;
                out.cpu = c.mapped + at;
                return out;
            }
            ++g_arena_chunk;
            g_arena_used = 0;
            continue;
        }
        ArenaChunk fresh;
        const uint64_t size = std::max<uint64_t>(kArenaChunkBytes, bytes + align);
        plume::RenderBufferFlags flags = plume::RenderBufferFlag::VERTEX | plume::RenderBufferFlag::CONSTANT;
        // On Vulkan the shaders reach their constants through buffer addresses.
        if (g_shader_format == plume::RenderShaderFormat::SPIRV) flags |= plume::RenderBufferFlag::DEVICE_ADDRESSABLE;
        fresh.buffer = g_device->createBuffer(plume::RenderBufferDesc::UploadBuffer(size, flags));
        if (fresh.buffer == nullptr) return out;
        fresh.mapped = static_cast<uint8_t*>(fresh.buffer->map());
        if (fresh.mapped == nullptr) return out;
        fresh.size = size;
        g_arena_chunks.push_back(std::move(fresh));
    }
}

void ArenaRewind() {
    g_arena_chunk = 0;
    g_arena_used = 0;
}

// ---------------------------------------------------------------- textures

// A texture fetch constant: six dwords of the device structure per sampler.
struct DecodedTexture {
    uint32_t base_address = 0;   // physical
    uint32_t width = 0, height = 0;
    uint32_t format = 0;
    uint32_t pitch = 0;          // in units of 32 texels
    bool tiled = false;
    uint32_t endianness = 0;
    uint32_t swizzle = 0;
    uint32_t mag_filter = 1, min_filter = 1;
    uint32_t clamp_x = 0, clamp_y = 0;
    bool valid = false;
};

DecodedTexture DecodeTextureFetch(const uint8_t* p) {
    DecodedTexture out;
    uint32_t d[6];
    for (uint32_t i = 0; i < 6; ++i) d[i] = LoadBE32(p + i * 4);
    const uint32_t type = d[0] & 0x3;
    out.pitch = (d[0] >> 22) & 0x1FF;
    out.tiled = ((d[0] >> 31) & 0x1) != 0;
    out.clamp_x = (d[0] >> 10) & 0x7;
    out.clamp_y = (d[0] >> 13) & 0x7;
    out.format = d[1] & 0x3F;
    out.endianness = (d[1] >> 6) & 0x3;
    out.base_address = ((d[1] >> 12) & 0xFFFFF) << 12;
    out.width = (d[2] & 0x1FFF) + 1;
    out.height = ((d[2] >> 13) & 0x1FFF) + 1;
    out.swizzle = (d[3] >> 1) & 0xFFF;
    out.mag_filter = (d[3] >> 19) & 0x3;
    out.min_filter = (d[3] >> 21) & 0x3;
    const uint32_t dimension = (d[5] >> 9) & 0x3;   // 1 = 2D
    out.valid = type == 2 && dimension == 1 && out.base_address != 0;
    return out;
}

uint32_t SwizzleLane(uint32_t swizzle, uint32_t lane) { return (swizzle >> (lane * 3)) & 0x7; }

// Where texel block (x, y) of a tiled texture is, in bytes from its start.
int32_t TiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bytes_per_block_log2) {
    pitch = (pitch + 31u) & ~31u;
    const int32_t macro = ((x >> 5) + (y >> 5) * int32_t(pitch >> 5)) << (bytes_per_block_log2 + 7);
    const int32_t micro = ((x & 7) + ((y & 0xE) << 2)) << bytes_per_block_log2;
    const int32_t offset = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4);
    return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
           (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

// The bytes a tiled texture of this many blocks occupies: the address range the
// tiling uses, which is not pitch times height.
uint32_t TiledSourceBytes(uint32_t width_blocks, uint32_t height_blocks, uint32_t pitch_blocks, uint32_t block_log2) {
    if (width_blocks == 0 || height_blocks == 0) return 0;
    uint32_t bound = uint32_t(TiledOffset2D(int32_t((width_blocks - 1u) & ~31u), int32_t((height_blocks - 1u) & ~31u),
                                            pitch_blocks, block_log2));
    switch (block_log2) {
        case 0: bound += 0xA00u; break;
        case 1: bound += 0xC00u; break;
        default: bound += 0x400u << block_log2; break;
    }
    return bound;
}

void ApplyEndianSwap(uint8_t* p, size_t bytes, uint32_t endianness) {
    switch (endianness) {
        case 1:   // 8 in 16
            for (size_t i = 0; i + 2 <= bytes; i += 2) std::swap(p[i], p[i + 1]);
            break;
        case 2:   // 8 in 32
            for (size_t i = 0; i + 4 <= bytes; i += 4) {
                std::swap(p[i], p[i + 3]);
                std::swap(p[i + 1], p[i + 2]);
            }
            break;
        case 3:   // 16 in 32
            for (size_t i = 0; i + 4 <= bytes; i += 4) {
                std::swap(p[i], p[i + 2]);
                std::swap(p[i + 1], p[i + 3]);
            }
            break;
        default: break;
    }
}

// Host memory for a physical address. The physical views all show the same
// memory, but only the one the game allocated through is committed.
const uint8_t* PhysicalMemory(const uint8_t* base, uint32_t phys, uint32_t size) {
    const uint32_t va = rl_guest_mem::PhysicalToVirtual(phys, size);
    return va != 0 ? rl_guest_mem::HostPointerUnchecked(base, va) : nullptr;
}

struct TextureUpload {
    std::vector<uint8_t> data;
    plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
    uint32_t row_bytes = 0;   // bytes in one row of blocks
    uint32_t rows = 0;        // rows of blocks
    uint32_t block = 1;       // texels along a block's edge
    uint32_t block_bytes = 4;
};

bool ReadTexture(const DecodedTexture& t, const uint8_t* base, TextureUpload& out) {
    constexpr uint32_t kFormat_8_8_8_8 = 6, kFormat_DXT1 = 18, kFormat_DXT2_3 = 19, kFormat_DXT4_5 = 20;
    if (t.format == kFormat_DXT1 || t.format == kFormat_DXT2_3 || t.format == kFormat_DXT4_5) {
        out.block_bytes = t.format == kFormat_DXT1 ? 8u : 16u;
        out.format = t.format == kFormat_DXT1     ? plume::RenderFormat::BC1_UNORM
                     : t.format == kFormat_DXT2_3 ? plume::RenderFormat::BC2_UNORM
                                                  : plume::RenderFormat::BC3_UNORM;
        out.block = 4;
        const uint32_t src_blocks = (std::max(t.pitch * 32u, t.width) + 3u) / 4u;
        const uint32_t dst_blocks = (t.width + 3u) / 4u;
        out.rows = (t.height + 3u) / 4u;
        out.row_bytes = dst_blocks * out.block_bytes;
        const uint32_t block_log2 = out.block_bytes == 8u ? 3u : 4u;
        const uint32_t needed = t.tiled ? TiledSourceBytes(src_blocks, out.rows, src_blocks, block_log2)
                                        : src_blocks * out.block_bytes * out.rows;
        const uint8_t* src = PhysicalMemory(base, t.base_address, needed);
        if (src == nullptr) return false;
        out.data.assign(size_t(out.row_bytes) * out.rows, 0);
        for (uint32_t by = 0; by < out.rows; ++by) {
            uint8_t* dst_row = out.data.data() + size_t(by) * out.row_bytes;
            if (!t.tiled) {
                std::memcpy(dst_row, src + size_t(by) * src_blocks * out.block_bytes, out.row_bytes);
                continue;
            }
            for (uint32_t bx = 0; bx < dst_blocks; ++bx) {
                const uint32_t off = uint32_t(TiledOffset2D(int32_t(bx), int32_t(by), src_blocks, block_log2));
                if (off + out.block_bytes > needed) continue;
                std::memcpy(dst_row + size_t(bx) * out.block_bytes, src + off, out.block_bytes);
            }
        }
        ApplyEndianSwap(out.data.data(), out.data.size(), t.endianness);
        return true;
    }
    if (t.format != kFormat_8_8_8_8) return false;
    out.format = plume::RenderFormat::R8G8B8A8_UNORM;
    out.block = 1;
    out.block_bytes = 4;
    out.row_bytes = t.width * 4u;
    out.rows = t.height;
    const uint32_t src_pitch = std::max(t.pitch * 32u, t.width);
    const uint32_t needed = t.tiled ? TiledSourceBytes(src_pitch, t.height, src_pitch, 2u) : src_pitch * t.height * 4u;
    const uint8_t* src = PhysicalMemory(base, t.base_address, needed);
    if (src == nullptr) return false;
    out.data.assign(size_t(t.width) * t.height * 4, 0);
    for (uint32_t y = 0; y < t.height; ++y) {
        for (uint32_t x = 0; x < t.width; ++x) {
            const uint32_t src_off = t.tiled ? uint32_t(TiledOffset2D(int32_t(x), int32_t(y), src_pitch, 2))
                                             : (y * src_pitch + x) * 4u;
            if (src_off + 4 > needed) continue;
            uint8_t px[4];
            std::memcpy(px, src + src_off, 4);
            ApplyEndianSwap(px, 4, t.endianness);
            uint8_t* d = out.data.data() + (size_t(y) * t.width + x) * 4;
            for (uint32_t lane = 0; lane < 4; ++lane) {
                const uint32_t sel = SwizzleLane(t.swizzle, lane);
                d[lane] = sel < 4 ? px[sel] : sel == 4 ? uint8_t(0) : sel == 5 ? uint8_t(255) : px[lane];
            }
        }
    }
    return true;
}

std::vector<std::unique_ptr<plume::RenderTexture>> g_textures;   // by heap slot
std::unordered_map<uint64_t, uint32_t> g_texture_slot;          // fetch constant -> heap slot
std::vector<std::unique_ptr<plume::RenderSampler>> g_samplers;   // by heap slot
std::unordered_map<uint32_t, uint32_t> g_sampler_slot;

bool UploadTexture(plume::RenderTexture* texture, uint32_t width, uint32_t height, const TextureUpload& up) {
    // Rows in the staging buffer are padded to the 256 bytes D3D12 asks for.
    const uint32_t padded = (up.row_bytes + 255u) & ~255u;
    auto staging = g_device->createBuffer(plume::RenderBufferDesc::UploadBuffer(uint64_t(padded) * up.rows));
    if (staging == nullptr) return false;
    auto* dst = static_cast<uint8_t*>(staging->map());
    if (dst == nullptr) return false;
    for (uint32_t y = 0; y < up.rows; ++y) {
        std::memcpy(dst + size_t(y) * padded, up.data.data() + size_t(y) * up.row_bytes, up.row_bytes);
    }
    staging->unmap();
    const uint32_t footprint_texels = (padded / up.block_bytes) * up.block;

    g_upload_cmd->begin();
    const plume::RenderTextureBarrier to_dst(texture, plume::RenderTextureLayout::COPY_DEST);
    g_upload_cmd->barriers(plume::RenderBarrierStage::COPY, nullptr, 0, &to_dst, 1);
    g_upload_cmd->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(texture),
        plume::RenderTextureCopyLocation::PlacedFootprint(staging.get(), up.format, width, height, 1,
                                                          footprint_texels));
    const plume::RenderTextureBarrier to_read(texture, plume::RenderTextureLayout::SHADER_READ);
    g_upload_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_read, 1);
    g_upload_cmd->end();
    const plume::RenderCommandList* lists[] = {g_upload_cmd.get()};
    g_queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, g_upload_fence.get());
    g_queue->waitForCommandFence(g_upload_fence.get());
    return true;
}

// The heap slot of the texture a fetch constant names; 0 (a white texel) when
// it cannot be read. A texture is uploaded once: a later change of its bytes is
// not seen yet.
uint32_t EnsureTexture(const DecodedTexture& t, const uint8_t* base) {
    const uint32_t words[8] = {t.base_address, t.width, t.height, t.format, t.pitch, t.tiled, t.endianness, t.swizzle};
    const uint64_t key = Fnv(words, sizeof(words));
    auto it = g_texture_slot.find(key);
    if (it != g_texture_slot.end()) return it->second;

    uint32_t slot = 0;
    TextureUpload up;
    if (g_textures.size() >= kTextureHeapSize) {
        SayOnce("more textures than the heap holds");
    } else if (!ReadTexture(t, base, up)) {
        SayOnce(fmt::format("texture format {} ({}x{}, {})", t.format, t.width, t.height,
                            t.tiled ? "tiled" : "linear"));
    } else {
        auto texture = g_device->createTexture(plume::RenderTextureDesc::Texture2D(t.width, t.height, 1, up.format));
        if (texture != nullptr && UploadTexture(texture.get(), t.width, t.height, up)) {
            slot = uint32_t(g_textures.size());
            g_texture_set->setTexture(slot, texture.get(), plume::RenderTextureLayout::SHADER_READ);
            g_textures.push_back(std::move(texture));
            if (slot <= 24) {
                REXLOG_WARN("rl_plume: texture {:08X} {}x{} format {} {} in heap slot {}", t.base_address, t.width,
                            t.height, t.format, t.tiled ? "tiled" : "linear", slot);
            }
        }
    }
    g_texture_slot[key] = slot;
    return slot;
}

plume::RenderTextureAddressMode AddressModeFromClamp(uint32_t clamp) {
    using A = plume::RenderTextureAddressMode;
    switch (clamp) {
        case 0: return A::WRAP;
        case 1: return A::MIRROR;
        case 2: case 4: return A::CLAMP;
        case 3: case 5: return A::MIRROR_ONCE;
        case 6: case 7: return A::BORDER;
        default: return A::WRAP;
    }
}

uint32_t EnsureSampler(const DecodedTexture& t) {
    const uint32_t mag_point = t.mag_filter == 0 ? 1u : 0u;
    const uint32_t min_point = t.min_filter == 0 ? 1u : 0u;
    const uint32_t key = mag_point | (min_point << 1) | (t.clamp_x << 2) | (t.clamp_y << 5);
    auto it = g_sampler_slot.find(key);
    if (it != g_sampler_slot.end()) return it->second;
    if (g_samplers.size() >= kSamplerHeapSize) return 0;
    plume::RenderSamplerDesc desc;
    desc.magFilter = mag_point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
    desc.minFilter = min_point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
    desc.mipmapMode = plume::RenderMipmapMode::NEAREST;
    desc.addressU = AddressModeFromClamp(t.clamp_x);
    desc.addressV = AddressModeFromClamp(t.clamp_y);
    desc.addressW = desc.addressU;
    auto sampler = g_device->createSampler(desc);
    if (sampler == nullptr) return 0;
    const uint32_t slot = uint32_t(g_samplers.size());
    g_sampler_set->setSampler(slot, sampler.get());
    g_samplers.push_back(std::move(sampler));
    g_sampler_slot[key] = slot;
    return slot;
}

// ---------------------------------------------------------------- layout, heaps, frame target

bool EnsureResources() {
    if (g_resources_tried) return g_resources_ok;
    g_resources_tried = true;

    // The bindings XenosRecomp's shaders declare: three unbounded texture
    // arrays (2D in space0, 3D in space1, cube in space2), an unbounded sampler
    // array (space3), and in space4 the vertex constants (b0), the pixel
    // constants (b1) and the shared constants (b2).
    plume::RenderPipelineLayoutBuilder builder;
    builder.begin(false, true);   // an input layout is used
    plume::RenderDescriptorSetBuilder textures;
    textures.begin();
    textures.addTexture(0, kTextureHeapSize);
    textures.end(true, kTextureHeapSize);
    builder.addDescriptorSet(textures);
    builder.addDescriptorSet(textures);
    builder.addDescriptorSet(textures);
    plume::RenderDescriptorSetBuilder samplers;
    samplers.begin();
    samplers.addSampler(0, kSamplerHeapSize);
    samplers.end(true, kSamplerHeapSize);
    builder.addDescriptorSet(samplers);
    if (g_shader_format == plume::RenderShaderFormat::SPIRV) {
        // On Vulkan the three constant buffers arrive as buffer addresses in
        // one 24-byte push-constant block.
        builder.addPushConstant(0, 4, 24, plume::RenderShaderStageFlag::VERTEX | plume::RenderShaderStageFlag::PIXEL);
    } else {
        builder.addRootDescriptor(0, 4, plume::RenderRootDescriptorType::CONSTANT_BUFFER);
        builder.addRootDescriptor(1, 4, plume::RenderRootDescriptorType::CONSTANT_BUFFER);
        builder.addRootDescriptor(2, 4, plume::RenderRootDescriptorType::CONSTANT_BUFFER);
    }
    builder.end();
    g_pipeline_layout = builder.create(g_device.get());
    g_texture_set = textures.create(g_device.get());
    g_sampler_set = samplers.create(g_device.get());
    if (g_pipeline_layout == nullptr || g_texture_set == nullptr || g_sampler_set == nullptr) {
        REXLOG_WARN("rl_plume: the pipeline layout or the descriptor heaps could not be made");
        return false;
    }

    // Heap slot 0 of each: a white texel and a plain sampler, for a sampler the
    // renderer could not resolve.
    {
        TextureUpload white;
        white.data.assign(4, 255);
        white.format = plume::RenderFormat::R8G8B8A8_UNORM;
        white.row_bytes = 4;
        white.rows = 1;
        auto texture = g_device->createTexture(plume::RenderTextureDesc::Texture2D(1, 1, 1, white.format));
        if (texture == nullptr || !UploadTexture(texture.get(), 1, 1, white)) return false;
        g_texture_set->setTexture(0, texture.get(), plume::RenderTextureLayout::SHADER_READ);
        g_textures.push_back(std::move(texture));
        auto sampler = g_device->createSampler(plume::RenderSamplerDesc());
        if (sampler == nullptr) return false;
        g_sampler_set->setSampler(0, sampler.get());
        g_samplers.push_back(std::move(sampler));
    }

    g_color = g_device->createTexture(plume::RenderTextureDesc::ColorTarget(kFrameW, kFrameH, kColorFormat));
    g_depth = g_device->createTexture(plume::RenderTextureDesc::DepthTarget(kFrameW, kFrameH, kDepthFormat));
    if (g_color == nullptr || g_depth == nullptr) {
        REXLOG_WARN("rl_plume: the frame target could not be made");
        return false;
    }
    const plume::RenderTexture* color = g_color.get();
    g_frame_fb = g_device->createFramebuffer(plume::RenderFramebufferDesc(&color, 1, g_depth.get()));
    if (g_frame_fb == nullptr) return false;
    REXLOG_WARN("rl_plume: frame target {}x{}, pipeline layout and heaps ready", kFrameW, kFrameH);
    g_resources_ok = true;
    return true;
}

bool g_frame_target_cleared = false;

// Start recording the frame, if it is not being recorded already.
bool OpenFrame() {
    if (g_frame_open) return true;
    if (!InitLocked() || !EnsureResources()) return false;
    g_cmd->begin();
    const plume::RenderTextureBarrier to_write[] = {
        plume::RenderTextureBarrier(g_color.get(), plume::RenderTextureLayout::COLOR_WRITE),
        plume::RenderTextureBarrier(g_depth.get(), plume::RenderTextureLayout::DEPTH_WRITE),
    };
    g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, to_write, 2);
    g_cmd->setFramebuffer(g_frame_fb.get());
    if (!g_frame_target_cleared) {
        // The console's frame persists from one Swap to the next, so only the
        // game's own clears clear it; this one is for the target's first use.
        g_frame_target_cleared = true;
        g_cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
        g_cmd->clearDepthStencil(true, false, 1.0f, 0);
    }
    g_frame_open = true;
    return true;
}

// ---------------------------------------------------------------- pipelines

struct ElementPlan {
    uint32_t offset = 0, bytes = 0, endian = 0;
};
struct Pipeline {
    std::unique_ptr<plume::RenderPipeline> pipeline;
    std::vector<ElementPlan> plan;   // which bytes of a vertex to swap, and how
    bool usable = false;
};
std::unordered_map<uint64_t, Pipeline> g_pipelines;

struct PipelineKey {
    uint64_t vs, ps, decl;
    uint32_t vs_spec, ps_spec, stride, topology, blend, depth, mask;
};

Pipeline& GetPipeline(const PipelineKey& key, const FileEntry& vs, const FileEntry& ps, const Decl& decl) {
    const uint64_t h = Fnv(&key, sizeof(key));
    auto it = g_pipelines.find(h);
    if (it != g_pipelines.end()) return it->second;
    Pipeline& out = g_pipelines[h];

    // One input per input of the vertex shader, found in the declaration by
    // usage. Only stream 0 so far: that is all a DrawVerticesUP has.
    std::vector<plume::RenderInputElement> elements;
    for (uint32_t i = 0; i < vs.element_count; ++i) {
        const FileElement& fe = g_file_elements[vs.first_element + i];
        const DeclElement* found = nullptr;
        for (const DeclElement& de : decl.elements) {
            if (de.usage == fe.usage && de.usage_index == fe.usage_index) found = &de;
        }
        if (found == nullptr) {
            SayOnce(fmt::format("vertex shader {:016x} reads {}{}, which the declaration does not have", vs.hash,
                                SemanticName(fe.usage), fe.usage_index));
            return out;
        }
        if (found->stream != 0) {
            SayOnce("a vertex input on a stream other than 0");
            return out;
        }
        const plume::RenderFormat format = HostVertexFormat(found->type);
        const uint32_t bytes = VertexFormatBytes(found->type & 0x3F);
        if (format == plume::RenderFormat::UNKNOWN || bytes == 0 || found->offset + bytes > key.stride) {
            SayOnce(fmt::format("vertex declaration type {:08X} for {}{}", found->type, SemanticName(fe.usage),
                                fe.usage_index));
            return out;
        }
        // The translated shader reads each input in the component order its
        // fetch instruction had when it was compiled. When that is not memory
        // order the bytes would have to be reordered here.
        for (uint32_t lane = 0; lane < 4; ++lane) {
            const uint32_t sel = SwizzleLane(fe.swizzle, lane);
            if (fe.swizzle != 0xFFFF && sel < 4 && sel != lane) {
                SayOnce(fmt::format("vertex shader {:016x} reads {}{} in a component order of its own ({:03X})",
                                    vs.hash, SemanticName(fe.usage), fe.usage_index, fe.swizzle));
                break;
            }
        }
        elements.emplace_back(SemanticName(fe.usage), fe.usage_index, VulkanLocation(fe.usage, fe.usage_index), format,
                              0, found->offset);
        out.plan.push_back({found->offset, bytes, (found->type >> 6) & 0x3});
    }

    plume::RenderShader* vs_shader = GetShader(vs, key.vs_spec);
    plume::RenderShader* ps_shader = GetShader(ps, key.ps_spec);
    if (vs_shader == nullptr || ps_shader == nullptr) return out;

    const plume::RenderInputSlot slot(0, key.stride);
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipeline_layout.get();
    desc.vertexShader = vs_shader;
    desc.pixelShader = ps_shader;
    desc.inputSlots = &slot;
    desc.inputSlotsCount = 1;
    desc.inputElements = elements.data();
    desc.inputElementsCount = uint32_t(elements.size());
    desc.renderTargetFormat[0] = kColorFormat;
    desc.renderTargetBlend[0] = BlendDescFromControl(key.blend, uint8_t(key.mask & 0xF));
    desc.renderTargetCount = 1;
    desc.depthTargetFormat = kDepthFormat;
    ApplyDepthControl(desc, key.depth);
    desc.primitiveTopology = key.topology == 6 ? plume::RenderPrimitiveTopology::TRIANGLE_STRIP
                                               : plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;   // culling is not done yet
    // Vulkan takes the shaders' switches here; the DXIL has them compiled in.
    const plume::RenderSpecConstant spec(0, (key.vs_spec & vs.spec_mask) | (key.ps_spec & ps.spec_mask));
    if (g_shader_format == plume::RenderShaderFormat::SPIRV) {
        desc.specConstants = &spec;
        desc.specConstantsCount = 1;
    }
    out.pipeline = g_device->createGraphicsPipeline(desc);
    out.usable = out.pipeline != nullptr;
    if (!out.usable) {
        REXLOG_WARN("rl_plume: pipeline for {:016x} + {:016x} could not be made", vs.hash, ps.hash);
    } else if (g_pipelines.size() <= 32) {
        REXLOG_WARN("rl_plume: pipeline {}: vs {:016x} ps {:016x}, {} inputs, stride {}, blend {:08X}, depth {:08X}",
                    g_pipelines.size(), vs.hash, ps.hash, elements.size(), key.stride, key.blend, key.depth);
    }
    return out;
}

// ---------------------------------------------------------------- draws

// D3DDevice_DrawVerticesUP(device, primitive type, vertex count, vertex data, stride).
Outcome DrawUP(const PPCContext& ctx, const uint8_t* base) {
    if (!g_in_tiling) return kOutsideMainPass;
    const uint32_t primitive = ctx.r4.u32, count = ctx.r5.u32, data_ea = ctx.r6.u32, stride = ctx.r7.u32;
    if (primitive != 4 && primitive != 6) {
        SayOnce(fmt::format("primitive type {}", primitive));
        return kTopology;
    }
    if (count == 0 || stride == 0 || count > 65536 || stride > 256) return kVertexLayout;
    const uint8_t* device = rl_guest_mem::Resolve(base, ctx.r3.u32, 13000);
    const uint8_t* vertices = rl_guest_mem::Resolve(base, data_ea, count * stride);
    if (device == nullptr || vertices == nullptr) return kNoMemory;

    const uint32_t vs_object = LoadBE32(device + dev::kVs), ps_object = LoadBE32(device + dev::kPs);
    const uint64_t vs_hash = rl_d3d9_trace::ShaderHashOfObject(vs_object);
    const uint64_t ps_hash = rl_d3d9_trace::ShaderHashOfObject(ps_object);
    if (vs_hash == 0 || ps_hash == 0) return kNoShaderObject;
    auto vs_it = g_entry_by_hash.find(vs_hash), ps_it = g_entry_by_hash.find(ps_hash);
    if (vs_it == g_entry_by_hash.end() || ps_it == g_entry_by_hash.end()) {
        SayOnce(fmt::format("shader {:016x} is not in rally_shaders.bin",
                            vs_it == g_entry_by_hash.end() ? vs_hash : ps_hash));
        return kNoTranslatedShader;
    }
    auto decl_it = g_decls.find(LoadBE32(device + dev::kDecl));
    if (decl_it == g_decls.end()) return kNoDeclaration;

    // RB_COLORCONTROL: the alpha test's comparison in bits 0-2, its enable in
    // bit 3. The translated shaders have one form of the test, "greater".
    const uint32_t color_control = LoadBE32(device + dev::kColorControl);
    const bool alpha_test = (color_control & 0x8) != 0 && (color_control & 0x7) != 7;
    if (alpha_test && (color_control & 0x7) != 4 && (color_control & 0x7) != 6) {
        SayOnce(fmt::format("alpha test comparison {}", color_control & 0x7));
    }

    PipelineKey key;
    std::memset(&key, 0, sizeof(key));
    key.vs = vs_hash;
    key.ps = ps_hash;
    key.decl = decl_it->second.content_hash;
    key.vs_spec = 0;
    key.ps_spec = alpha_test ? kSpecAlphaTest : 0u;
    key.stride = stride;
    key.topology = primitive;
    key.blend = LoadBE32(device + dev::kBlendControl0);
    key.depth = LoadBE32(device + dev::kDepthControl);
    key.mask = LoadBE32(device + dev::kColorMask) & 0xF;
    Pipeline& pipeline = GetPipeline(key, *vs_it->second, *ps_it->second, decl_it->second);
    if (!pipeline.usable) return pipeline.pipeline == nullptr && !pipeline.plan.empty() ? kPipelineFailed : kVertexLayout;

    if (!OpenFrame()) return kNoMemory;

    // The vertices: the guest's bytes, each used element swapped to host order.
    UploadSpan vb = ArenaTake(uint64_t(count) * stride, 16);
    // The constants: 256 float4 for each stage, and the shared block.
    UploadSpan cb_vs = ArenaTake(4096, 256), cb_ps = ArenaTake(4096, 256), cb_shared = ArenaTake(1024, 256);
    if (!vb || !cb_vs || !cb_ps || !cb_shared) return kNoMemory;
    std::memcpy(vb.cpu, vertices, size_t(count) * stride);
    for (uint32_t v = 0; v < count; ++v) {
        for (const ElementPlan& e : pipeline.plan) ApplyEndianSwap(vb.cpu + size_t(v) * stride + e.offset, e.bytes, e.endian);
    }
    std::memcpy(cb_vs.cpu, device + dev::kVsFloatConstants, 4096);
    ApplyEndianSwap(cb_vs.cpu, 4096, 2);
    std::memcpy(cb_ps.cpu, device + dev::kPsFloatConstants, 4096);
    ApplyEndianSwap(cb_ps.cpu, 4096, 2);

    // The viewport, from the scale and offset the device holds for it.
    const uint8_t* vp = device + dev::kViewportScaleOffset;
    const float x_scale = LoadBEFloat(vp), x_offset = LoadBEFloat(vp + 4);
    const float y_scale = LoadBEFloat(vp + 8), y_offset = LoadBEFloat(vp + 12);
    const float z_scale = LoadBEFloat(vp + 16), z_offset = LoadBEFloat(vp + 20);
    const float half_w = x_scale < 0 ? -x_scale : x_scale, half_h = y_scale < 0 ? -y_scale : y_scale;
    plume::RenderViewport viewport(x_offset - half_w, y_offset - half_h, half_w * 2.0f, half_h * 2.0f, z_offset,
                                   z_offset + z_scale);
    if (!(viewport.width >= 1.0f) || !(viewport.height >= 1.0f)) {
        viewport = plume::RenderViewport(0.0f, 0.0f, float(kFrameW), float(kFrameH));
    }
    if (LoadBE32(device + dev::kScissorEnable) != 0) SayOnce("the scissor rectangle");

    // The shared block (XenosRecomp's layout): heap slots of each sampler's 2D
    // texture in c0-c3, of its 3D texture in c4-c7, of its cube texture in
    // c8-c11, of its sampler in c12-c15; then the bool constants, the swapped
    // texture coordinates, the half-pixel offset and the alpha threshold.
    uint32_t shared[64][4] = {};
    for (uint32_t s = 0; s < 16; ++s) {
        const DecodedTexture t = DecodeTextureFetch(device + dev::kTextureFetch + 24 * s);
        if (!t.valid) continue;
        shared[s / 4][s % 4] = EnsureTexture(t, base);
        shared[12 + s / 4][s % 4] = EnsureSampler(t);
    }
    shared[16][0] = (LoadBE32(device + dev::kVsBools) & 0xFFFFu) | (LoadBE32(device + dev::kPsBools) << 16);
    // Direct3D 9 puts pixel centres on whole numbers and the host puts them on
    // halves; with the console's own half-pixel offset off (bit 0 of
    // PA_SU_VTX_CNTL clear) the picture moves by half a pixel.
    if ((LoadBE32(device + dev::kVtxCntl) & 1u) == 0) {
        const float half_pixel[2] = {1.0f / viewport.width, -1.0f / viewport.height};
        std::memcpy(&shared[16][2], half_pixel, sizeof(half_pixel));
    }
    const float alpha_ref = LoadBEFloat(device + dev::kAlphaRef);
    std::memcpy(&shared[17][0], &alpha_ref, sizeof(alpha_ref));
    std::memcpy(cb_shared.cpu, shared, sizeof(shared));

    g_cmd->setPipeline(pipeline.pipeline.get());
    g_cmd->setGraphicsPipelineLayout(g_pipeline_layout.get());
    if (g_shader_format == plume::RenderShaderFormat::SPIRV) {
        const uint64_t addresses[3] = {
            cb_vs.buffer->getDeviceAddress() + cb_vs.offset,
            cb_ps.buffer->getDeviceAddress() + cb_ps.offset,
            cb_shared.buffer->getDeviceAddress() + cb_shared.offset,
        };
        g_cmd->setGraphicsPushConstants(0, addresses, 0, sizeof(addresses));
    } else {
        g_cmd->setGraphicsRootDescriptor(cb_vs.buffer->at(cb_vs.offset), 0);
        g_cmd->setGraphicsRootDescriptor(cb_ps.buffer->at(cb_ps.offset), 1);
        g_cmd->setGraphicsRootDescriptor(cb_shared.buffer->at(cb_shared.offset), 2);
    }
    g_cmd->setGraphicsDescriptorSet(g_texture_set.get(), 0);
    g_cmd->setGraphicsDescriptorSet(g_sampler_set.get(), 3);
    const plume::RenderRect scissor(0, 0, int32_t(kFrameW), int32_t(kFrameH));
    g_cmd->setViewports(&viewport, 1);
    g_cmd->setScissors(&scissor, 1);
    const plume::RenderVertexBufferView view(vb.buffer->at(vb.offset), count * stride);
    const plume::RenderInputSlot slot(0, stride);
    g_cmd->setVertexBuffers(0, &view, 1, &slot);
    g_cmd->drawInstanced(count, 1, 0, 0);
    return kDrawn;
}

// D3DDevice_ClearF(device, flags, rectangle, colour, z in f1, stencil). The low
// four flag bits are the colour channels, 0x10 is depth, 0x20 is stencil.
void ClearF(const PPCContext& ctx, const uint8_t* base) {
    if (!g_in_tiling || !OpenFrame()) return;
    const uint32_t flags = ctx.r4.u32;
    plume::RenderRect rect;
    const plume::RenderRect* rects = nullptr;
    if (GuestPtr(ctx.r5.u32)) {
        if (const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r5.u32, 16)) {
            rect = plume::RenderRect(int32_t(LoadBE32(p)), int32_t(LoadBE32(p + 4)), int32_t(LoadBE32(p + 8)),
                                     int32_t(LoadBE32(p + 12)));
            rects = &rect;
        }
    }
    if ((flags & 0xF) != 0) {
        float c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (GuestPtr(ctx.r6.u32)) {
            if (const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r6.u32, 16)) {
                for (uint32_t i = 0; i < 4; ++i) c[i] = LoadBEFloat(p + 4 * i);
            }
        }
        g_cmd->clearColor(0, plume::RenderColor(c[0], c[1], c[2], c[3]), rects, rects != nullptr ? 1 : 0);
    }
    if ((flags & 0x10) != 0) {
        g_cmd->clearDepthStencil(true, false, float(ctx.f1.f64), 0, rects, rects != nullptr ? 1 : 0);
    }
}

// The guest's Swap: finish the frame, copy the frame target into the window's
// next image and present it.
void SwapLocked() {
    ++g_swaps;
    if (!InitLocked() || !EnsureResources() || !EnsureSwapchain()) return;
    uint32_t index = 0;
    const bool acquired = g_swapchain->acquireTexture(g_acquire_sem.get(), &index) &&
                          index < g_backbuffer_fbs.size() && g_swapchain->getTexture(index) != nullptr;
    // With no clear and no draw this frame there is still a picture to show:
    // the frame target holds the last one.
    if (!OpenFrame()) return;
    if (acquired) {
        plume::RenderTexture* backbuffer = g_swapchain->getTexture(index);
        const uint32_t w = std::min(kFrameW, g_swapchain->getWidth()), h = std::min(kFrameH, g_swapchain->getHeight());
        if (w != g_swapchain->getWidth() || h != g_swapchain->getHeight()) {
            // The window is larger than the frame and there is no scaled copy
            // yet: the frame goes in the corner of a black window.
            SayOnce("a window that is not the frame's size (the picture is copied, not scaled)");
            const plume::RenderTextureBarrier to_target(backbuffer, plume::RenderTextureLayout::COLOR_WRITE);
            g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_target, 1);
            g_cmd->setFramebuffer(g_backbuffer_fbs[index].get());
            g_cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
        }
        const plume::RenderTextureBarrier to_copy[] = {
            plume::RenderTextureBarrier(g_color.get(), plume::RenderTextureLayout::COPY_SOURCE),
            plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::COPY_DEST),
        };
        g_cmd->barriers(plume::RenderBarrierStage::COPY, nullptr, 0, to_copy, 2);
        const plume::RenderBox box(0, 0, int32_t(w), int32_t(h));
        g_cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(backbuffer),
                                 plume::RenderTextureCopyLocation::Subresource(g_color.get()), 0, 0, 0, &box);
        const plume::RenderTextureBarrier to_present(backbuffer, plume::RenderTextureLayout::PRESENT);
        g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_present, 1);
    }
    g_cmd->end();
    g_frame_open = false;

    const plume::RenderCommandList* lists[] = {g_cmd.get()};
    plume::RenderCommandSemaphore* acquire[] = {g_acquire_sem.get()};
    plume::RenderCommandSemaphore* rendered[] = {g_render_sem.get()};
    if (acquired) {
        g_queue->executeCommandLists(lists, 1, acquire, 1, rendered, 1, g_fence.get());
    } else {
        g_queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, g_fence.get());
    }
    g_queue->waitForCommandFence(g_fence.get());
    if (acquired) {
        g_swapchain->present(index, rendered, 1);
        ++g_presents;
    }
    ArenaRewind();
}

void Report() {
    std::string line;
    uint64_t total = 0;
    for (uint32_t i = 0; i < kOutcomeCount; ++i) {
        total += g_outcomes[i];
        if (g_outcomes[i] != 0) line += fmt::format("{}{} {}", line.empty() ? "" : ", ", g_outcomes[i], kOutcomeNames[i]);
    }
    REXLOG_WARN("rl_plume: frame {}: {} presents, {} pipelines, {} textures; draws since the last report: {} ({})",
                g_swaps, g_presents, g_pipelines.size(), g_textures.size(), total, line.empty() ? "none" : line);
    std::fill(std::begin(g_outcomes), std::end(g_outcomes), 0);
}

}  // namespace

void SetEnabled(bool on) {
    g_enabled.store(on, std::memory_order_release);
    if (on) REXLOG_WARN("rl_plume: the native renderer draws this run (--gpu_plugin=xenos for the emulated one)");
}

bool Enabled() { return g_enabled.load(std::memory_order_acquire); }

void SetHostWindow(void* native_handle) {
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    // Never swap a handle out from under a live swap chain.
    if (native_handle == nullptr || g_window != nullptr) return;
    g_window = static_cast<HWND>(native_handle);
    REXLOG_WARN("rl_plume: presenting into the application's window");
#else
    (void)native_handle;
#endif
}

void Pre(size_t index, const PPCContext& ctx, const uint8_t* base) {
    if (!Enabled()) return;
    const Indices& x = Idx();
    const int i = static_cast<int>(index);
    if (i == x.create_decl) {
        ReadDeclElements(ctx.r3.u32, base);
        return;
    }
    if (i != x.swap && i != x.draw_up && i != x.draw && i != x.draw_indexed && i != x.clear_f &&
        i != x.begin_tiling && i != x.end_tiling) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (i == x.draw_up) {
        g_outcomes[DrawUP(ctx, base)] += 1;
    } else if (i == x.draw || i == x.draw_indexed) {
        g_outcomes[g_in_tiling ? kFromBuffers : kOutsideMainPass] += 1;
    } else if (i == x.clear_f) {
        ClearF(ctx, base);
    } else if (i == x.begin_tiling) {
        g_in_tiling = true;
    } else if (i == x.end_tiling) {
        g_in_tiling = false;
    } else if (i == x.swap) {
        g_in_tiling = false;
        SwapLocked();
        if (g_swaps == 1 || g_swaps % 300 == 0) Report();
    }
}

void Post(size_t index, const PPCContext& ctx, const uint8_t* /*base*/) {
    if (!Enabled()) return;
    if (static_cast<int>(index) != Idx().create_decl) return;
    if (!t_pending_decl_valid) return;
    t_pending_decl_valid = false;
    if (ctx.r3.u32 == 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_decls.size() < 12) {
        std::string text;
        for (const DeclElement& e : t_pending_decl.elements) {
            text += fmt::format(" [{}{} stream {} +{} type {:08X}]", SemanticName(e.usage), e.usage_index, e.stream,
                                e.offset, e.type);
        }
        REXLOG_WARN("rl_plume: vertex declaration {:08X}:{}", ctx.r3.u32, text);
    }
    g_decls[ctx.r3.u32] = std::move(t_pending_decl);
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_queue != nullptr && g_fence != nullptr && g_presents != 0) g_queue->waitForCommandFence(g_fence.get());
    g_pipelines.clear();
    g_host_shaders.clear();
    g_frame_fb.reset();
    g_color.reset();
    g_depth.reset();
    g_textures.clear();
    g_samplers.clear();
    g_texture_set.reset();
    g_sampler_set.reset();
    g_pipeline_layout.reset();
    g_arena_chunks.clear();
    g_backbuffer_fbs.clear();
    g_swapchain.reset();
    g_acquire_sem.reset();
    g_render_sem.reset();
    g_fence.reset();
    g_upload_fence.reset();
    g_cmd.reset();
    g_upload_cmd.reset();
    g_queue.reset();
    g_device.reset();
    g_interface.reset();
}

}  // namespace rl_plume
