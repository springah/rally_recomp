// SEGA Rally Online Arcade -- D3D9 call tracer (an opt-in instrument).
//
// Pass-through hooks over the guest's statically linked Xbox 360 D3D9: every
// entry point the game's own code calls (rl_d3d9_table.inc, generated outside
// this repo by projects/_tools/rally_d3d9_sigscan/gen_trace.py). Each hook
// records and then calls __imp__ through, so a traced run behaves as an
// untraced one. Purpose: turn the static map (which entry points are
// reachable) into a run-time profile (which fire, how often per frame) before
// any native renderer work, the way daytona_recomp's phase 0 did.
//
// Off unless RL_TRACE_D3D9 is set in the environment; then the profile goes to
// the log every 600 frames. RL_DUMP_SHADERS additionally writes every shader
// container the game creates to ./rl_shaders/.
//
// The D3D9 names come from XDK 20500's d3d9.lib; the game was built with XDK
// 20353, so many entries have no name yet.

#include "rally_init.h"
#include "rl_plume.h"
#include "rl_shadow.h"

#include <rex/hook.h>
#include <rex/logging.h>

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace rl_d3d9_trace {
namespace {

struct Entry {
    const char* sym;
    const char* name;
    uint16_t ninsn;
    uint16_t game_callers;
};

#define RL_D3D9(sub, idx, name, ninsn, callers) {#sub, name, ninsn, callers},
const Entry kEntries[] = {
#include "rl_d3d9_table.inc"
};
#undef RL_D3D9
constexpr size_t kEntryCount = sizeof(kEntries) / sizeof(kEntries[0]);

std::atomic<uint64_t> g_calls[kEntryCount];
uint64_t g_calls_at_last_dump[kEntryCount];
std::atomic<uint64_t> g_frames{0};
uint64_t g_frames_at_last_dump = 0;

// Shader containers seen at the two creation entry points.
std::mutex g_shader_mutex;
std::unordered_set<uint64_t> g_shaders_seen;
uint32_t g_vs_unique = 0, g_ps_unique = 0;
std::atomic<uint32_t> g_shader_calls{0};

// Which of the created shaders are drawn with. A create call's container hash
// is paired with the shader object it returns (r3 after the call); the object
// last given to SetVertexShader / SetPixelShader is the one a draw uses.
thread_local uint64_t t_pending_hash = 0;
std::unordered_map<uint32_t, uint64_t> g_object_hash;  // guest shader object -> container hash
uint32_t g_cur_vs = 0, g_cur_ps = 0;                   // guest objects, render thread
std::set<uint64_t> g_used_vs, g_used_ps;
std::set<std::pair<uint64_t, uint64_t>> g_used_pairs;
uint64_t g_draws_unknown_shader = 0;

// State census (all under g_shader_mutex): what kinds of thing the game draws
// with, read from the arguments of the calls and the D3D objects they name.
// Object layouts are XDK 20500's d3d9.h (the game's device offsets match it).
uint64_t g_prim_types[3][32];                       // [indexed, plain, user-pointer][D3DPRIMITIVETYPE]
uint64_t g_index_count = 0;                         // indices given to DrawIndexedVertices
std::map<uint32_t, uint64_t> g_texture_kinds;       // (dimension << 8 | GPU format) -> SetTexture calls
std::map<uint32_t, std::pair<uint32_t, uint32_t>> g_texture_max;  // same key -> largest width, height
std::set<uint32_t> g_textures_seen;                 // distinct texture objects
std::map<std::string, uint64_t> g_color_targets;    // "WxH fmt F msaa M" -> SetRenderTarget calls
std::map<std::string, uint64_t> g_depth_targets;
std::map<std::string, uint64_t> g_resolves;         // "flags X -> dim D fmt F WxH" -> Resolve calls
std::set<uint32_t> g_decls_seen;                    // distinct vertex declarations set

// The state shadow (RL_DUMP_FRAME) needs the shader bookkeeping done here too.
bool Enabled() {
    static const bool on = std::getenv("RL_TRACE_D3D9") != nullptr || std::getenv("RL_DUMP_SHADERS") != nullptr ||
                           rl_shadow::Enabled() || rl_plume::Enabled();
    return on;
}
// The periodic profile in the log: only when it was asked for.
bool ProfileWanted() {
    static const bool on = std::getenv("RL_TRACE_D3D9") != nullptr || std::getenv("RL_DUMP_SHADERS") != nullptr;
    return on;
}
bool DumpShaders() {
    static const bool on = std::getenv("RL_DUMP_SHADERS") != nullptr;
    return on;
}

int IndexOf(const char* name) {
    for (size_t i = 0; i < kEntryCount; ++i) {
        if (std::strcmp(kEntries[i].name, name) == 0) return static_cast<int>(i);
    }
    return -1;
}
int IndexOfSym(const char* sym) {
    for (size_t i = 0; i < kEntryCount; ++i) {
        if (std::strcmp(kEntries[i].sym, sym) == 0) return static_cast<int>(i);
    }
    return -1;
}

uint32_t LoadBE32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

uint64_t Fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// A D3DBaseTexture: the D3DResource header is 0x18 bytes, MipFlush follows, and
// the GPU texture fetch constant (6 dwords) sits at +0x1C.
void CensusTexture(uint32_t tex, const uint8_t* base) {
    if (tex < 0x10000u) return;
    const uint8_t* fc = base + tex + 0x1C;
    const uint32_t d1 = LoadBE32(fc + 4), d2 = LoadBE32(fc + 8), d5 = LoadBE32(fc + 20);
    const uint32_t key = (((d5 >> 9) & 3u) << 8) | (d1 & 0x3Fu);
    g_texture_kinds[key] += 1;
    auto& mx = g_texture_max[key];
    const bool volume = ((d5 >> 9) & 3u) == 2;  // 3D: width 11 bits, height 11, depth 10
    mx.first = std::max(mx.first, (d2 & (volume ? 0x7FFu : 0x1FFFu)) + 1);
    mx.second = std::max(mx.second, (volume ? (d2 >> 11) & 0x7FFu : (d2 >> 13) & 0x1FFFu) + 1);
    if (g_textures_seen.size() < 100000) g_textures_seen.insert(tex);
}

// A D3DSurface used as a render target: SurfaceInfo at +0x18 (MSAA samples in
// bits 16-17), ColorInfo / DepthInfo at +0x1C (format from bit 16), then the
// size word at +0x24: width - 1 in its top 14 bits, height - 1 in the next 15
// (checked against the resolves: 0x13FC16F8 is the 1280x736 main target, 736
// being 720 rounded up to the 32-line tile).
std::string DescribeSurface(uint32_t surface, const uint8_t* base, bool depth) {
    if (surface < 0x10000u) return "none";
    const uint8_t* p = base + surface;
    const uint32_t info = LoadBE32(p + 0x18), fmt = LoadBE32(p + 0x1C), size = LoadBE32(p + 0x24);
    char text[96];
    std::snprintf(text, sizeof(text), "%ux%u fmt %u msaa %u", (size >> 18) + 1, ((size >> 3) & 0x7FFFu) + 1,
                  depth ? (fmt >> 16) & 1u : (fmt >> 16) & 0xFu, (info >> 16) & 3u);
    return text;
}

// r3 of D3DDevice_CreatePixelShader / _CreateVertexShader is the container
// (XDK d3d9.h: one argument, no device). The vertex one has no name in the map
// yet; sub_8216EE90 is the candidate (same size, next to the pixel one), so the
// container magic decides, not the name.
void MaybeShader(uint32_t ea, const uint8_t* base, const char* sym) {
    if (ea < 0x40000000u) return;  // not a guest heap or image address
    const uint8_t* raw = base + ea;
    const uint32_t magic = LoadBE32(raw);
    if ((magic & 0xFFFFFFFEu) != 0x102A1100u) return;
    const bool is_vertex = (magic & 1u) != 0;
    const uint64_t total = static_cast<uint64_t>(LoadBE32(raw + 4)) + LoadBE32(raw + 8);
    g_shader_calls.fetch_add(1, std::memory_order_relaxed);
    if (total < 64 || total > (1u << 20)) return;
    const uint64_t hash = Fnv1a(raw, static_cast<size_t>(total));
    t_pending_hash = hash;
    rl_plume::ShaderCreated(hash, raw, static_cast<size_t>(total));
    std::lock_guard<std::mutex> lock(g_shader_mutex);
    if (!g_shaders_seen.insert(hash).second) return;
    (is_vertex ? g_vs_unique : g_ps_unique) += 1;
    if (g_vs_unique + g_ps_unique <= 4) {
        REXLOG_WARN("rl_d3d9: {} shader container at {:08X} ({} bytes) seen in {}", is_vertex ? "vertex" : "pixel",
                    ea, total, sym);
    }
    if (!DumpShaders()) return;
    std::error_code ec;
    std::filesystem::create_directories("rl_shaders", ec);
    char name[64];
    std::snprintf(name, sizeof(name), "rl_shaders/%s_%016llx.bin", is_vertex ? "vs" : "ps",
                  static_cast<unsigned long long>(hash));
    std::ofstream out(name, std::ios::binary);
    out.write(reinterpret_cast<const char*>(raw), static_cast<std::streamsize>(total));
}

void Dump(const char* reason) {
    const uint64_t frames = g_frames.load(std::memory_order_relaxed);
    const uint64_t span = frames - g_frames_at_last_dump;
    REXLOG_WARN("===== rl_d3d9 profile ({}): frame {}, {} frames since the last one =====", reason, frames, span);
    for (size_t i = 0; i < kEntryCount; ++i) {
        const uint64_t total = g_calls[i].load(std::memory_order_relaxed);
        if (total == 0) continue;
        const uint64_t delta = total - g_calls_at_last_dump[i];
        g_calls_at_last_dump[i] = total;
        REXLOG_WARN("  {} {:<44} total {:>9}  per frame {:>8.1f}", kEntries[i].sym,
                    kEntries[i].name[0] ? kEntries[i].name : "(unnamed)", total,
                    span ? static_cast<double>(delta) / static_cast<double>(span) : 0.0);
    }
    size_t silent = 0;
    for (size_t i = 0; i < kEntryCount; ++i) silent += g_calls[i].load(std::memory_order_relaxed) == 0;
    {
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        REXLOG_WARN("  shaders created: {} calls, {} distinct vertex, {} distinct pixel{}",
                    g_shader_calls.load(std::memory_order_relaxed), g_vs_unique, g_ps_unique,
                    DumpShaders() ? " (written to ./rl_shaders)" : "");
        REXLOG_WARN("  shaders drawn with so far: {} vertex, {} pixel, {} vertex+pixel pairs ({} draws with a "
                    "shader object no create call returned)",
                    g_used_vs.size(), g_used_ps.size(), g_used_pairs.size(), g_draws_unknown_shader);
        static const char* const kDrawKind[3] = {"DrawIndexedVertices", "DrawVertices", "DrawVerticesUP"};
        for (int k = 0; k < 3; ++k) {
            std::string line;
            for (int t = 0; t < 32; ++t) {
                if (g_prim_types[k][t]) line += fmt::format(" type {}: {}", t, g_prim_types[k][t]);
            }
            if (!line.empty()) REXLOG_WARN("  census {} primitive types:{}", kDrawKind[k], line);
        }
        REXLOG_WARN("  census indices drawn (DrawIndexedVertices): {}; distinct textures set: {}; distinct vertex "
                    "declarations set: {}", g_index_count, g_textures_seen.size(), g_decls_seen.size());
        for (const auto& [key, count] : g_texture_kinds) {
            const auto& mx = g_texture_max[key];
            REXLOG_WARN("  census texture dimension {} format {:>2}: {} SetTexture calls, largest {}x{}", key >> 8,
                        key & 0xFF, count, mx.first, mx.second);
        }
        for (const auto& [what, count] : g_color_targets) REXLOG_WARN("  census colour target {}: {}", what, count);
        for (const auto& [what, count] : g_depth_targets) REXLOG_WARN("  census depth target {}: {}", what, count);
        for (const auto& [what, count] : g_resolves) REXLOG_WARN("  census resolve {}: {}", what, count);
        if (DumpShaders()) {
            std::ofstream out("rl_shaders_used.txt", std::ios::trunc);
            for (const auto& [vs, ps] : g_used_pairs) {
                char line[64];
                std::snprintf(line, sizeof(line), "vs_%016llx ps_%016llx\n", static_cast<unsigned long long>(vs),
                              static_cast<unsigned long long>(ps));
                out << line;
            }
        }
    }
    REXLOG_WARN("===== {} of {} entry points have not fired =====", silent, kEntryCount);
    g_frames_at_last_dump = frames;
}

}  // namespace

void Record(size_t index, const PPCContext& ctx, const uint8_t* base) {
    if (!Enabled()) return;
    static const int kSwap = IndexOf("D3DDevice_Swap");
    static const int kCreatePs = IndexOf("D3DDevice_CreatePixelShader");
    static const int kCreateVsCandidate = IndexOfSym("sub_8216EE90");
    const int i = static_cast<int>(index);
    static const int kSetVs = IndexOf("D3DDevice_SetVertexShader");
    static const int kSetPs = IndexOf("D3DDevice_SetPixelShader");
    // BeginVertices is where DrawVerticesUP's draw happens inside the library.
    static const int kDraws[] = {IndexOf("D3DDevice_DrawIndexedVertices"), IndexOf("D3DDevice_DrawVertices"),
                                 IndexOf("D3DDevice_BeginVertices"), IndexOf("D3DDevice_DrawIndexedVerticesUP")};
    static const int kSetTexture = IndexOf("D3DDevice_SetTexture");
    static const int kSetTarget = IndexOf("D3DDevice_SetRenderTarget");
    static const int kSetDepth = IndexOf("D3DDevice_SetDepthStencilSurface");
    static const int kResolve = IndexOf("D3DDevice_Resolve");
    static const int kSetDecl = IndexOf("D3DDevice_SetVertexDeclaration");
    if (i == kCreatePs || i == kCreateVsCandidate) {
        t_pending_hash = 0;
        MaybeShader(ctx.r3.u32, base, kEntries[index].sym);
        return;
    }
    // The rest is the census the trace prints. The native renderer needs only
    // the shaders above; counting every call and every draw's shader pair was
    // 6 percent of the frame thread in a race (the profile of 2026-12-22).
    if (!ProfileWanted()) return;
    g_calls[index].fetch_add(1, std::memory_order_relaxed);
    if (i == kSetVs || i == kSetPs) {
        // D3DDevice_SetVertexShader(device, shader) / _SetPixelShader(device, shader): r4.
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        (i == kSetVs ? g_cur_vs : g_cur_ps) = ctx.r4.u32;
    } else if (i == kSetTexture) {
        // D3DDevice_SetTexture(device, sampler, texture, pending mask): r5.
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        CensusTexture(ctx.r5.u32, base);
    } else if (i == kSetTarget) {
        // D3DDevice_SetRenderTarget(device, index, surface): r5.
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        if (g_color_targets.size() < 64) g_color_targets[DescribeSurface(ctx.r5.u32, base, false)] += 1;
    } else if (i == kSetDepth) {
        // D3DDevice_SetDepthStencilSurface(device, surface): r4.
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        if (g_depth_targets.size() < 64) g_depth_targets[DescribeSurface(ctx.r4.u32, base, true)] += 1;
    } else if (i == kResolve) {
        // D3DDevice_Resolve(device, flags, source rect, destination texture, ...): r4, r6.
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        std::string what = fmt::format("flags {:08X} -> ", ctx.r4.u32);
        if (ctx.r6.u32 >= 0x10000u) {
            const uint8_t* fc = base + ctx.r6.u32 + 0x1C;
            const uint32_t d1 = LoadBE32(fc + 4), d2 = LoadBE32(fc + 8), d5 = LoadBE32(fc + 20);
            what += fmt::format("dimension {} format {} {}x{}", (d5 >> 9) & 3u, d1 & 0x3Fu, (d2 & 0x1FFFu) + 1,
                                ((d2 >> 13) & 0x1FFFu) + 1);
        } else {
            what += "no texture";
        }
        if (g_resolves.size() < 96) g_resolves[what] += 1;
    } else if (i == kSetDecl) {
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        if (g_decls_seen.size() < 100000) g_decls_seen.insert(ctx.r4.u32);
    }
    if (i == kDraws[0] || i == kDraws[1] || i == kDraws[2] || i == kDraws[3]) {
        std::lock_guard<std::mutex> lock(g_shader_mutex);
        // D3DDevice_DrawIndexedVertices(device, type, base vertex, start index, index count);
        // _DrawVertices(device, type, start vertex, vertex count); _BeginVertices(device, type, ...).
        const int kind = i == kDraws[0] ? 0 : (i == kDraws[1] ? 1 : 2);
        g_prim_types[kind][ctx.r4.u32 & 31u] += 1;
        if (kind == 0) g_index_count += ctx.r7.u32;
        const auto vs = g_object_hash.find(g_cur_vs);
        const auto ps = g_object_hash.find(g_cur_ps);
        if (vs == g_object_hash.end() || ps == g_object_hash.end()) {
            ++g_draws_unknown_shader;
        } else {
            g_used_vs.insert(vs->second);
            g_used_ps.insert(ps->second);
            g_used_pairs.emplace(vs->second, ps->second);
        }
    } else if (i == kSwap) {
        const uint64_t frame = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ProfileWanted() && (frame == 60 || frame % 600 == 0)) Dump("periodic");
    }
}

int IndexOfName(const char* name) { return IndexOf(name); }
const char* NameOf(size_t index) { return index < kEntryCount ? kEntries[index].name : ""; }
size_t EntryCount() { return kEntryCount; }
uint64_t ShaderHashOfObject(uint32_t shader_object) {
    std::lock_guard<std::mutex> lock(g_shader_mutex);
    const auto it = g_object_hash.find(shader_object);
    return it == g_object_hash.end() ? 0 : it->second;
}

// After the call: a create call's return value (r3) is the shader object.
void After(size_t index, const PPCContext& ctx) {
    if (!Enabled() || t_pending_hash == 0) return;
    static const int kCreatePs = IndexOf("D3DDevice_CreatePixelShader");
    static const int kCreateVsCandidate = IndexOfSym("sub_8216EE90");
    const int i = static_cast<int>(index);
    if (i != kCreatePs && i != kCreateVsCandidate) return;
    std::lock_guard<std::mutex> lock(g_shader_mutex);
    if (ctx.r3.u32 != 0) g_object_hash[ctx.r3.u32] = t_pending_hash;
    t_pending_hash = 0;
}

}  // namespace rl_d3d9_trace

#define RL_D3D9(sub, idx, name, ninsn, callers)      \
    REX_HOOK_RAW(sub) {                              \
        rl_d3d9_trace::Record((idx), ctx, base);     \
        rl_shadow::Pre((idx), ctx, base);            \
        rl_plume::Pre((idx), ctx, base);             \
        __imp__##sub(ctx, base);                     \
        rl_d3d9_trace::After((idx), ctx);            \
        rl_shadow::Post((idx), ctx, base);           \
        rl_plume::Post((idx), ctx, base);            \
    }
#include "rl_d3d9_table.inc"
#undef RL_D3D9

// The library routine that sends blocks of shader constants from the device
// structure to the GPU (not a Direct3D call of its own, so not in the table).
REX_HOOK_RAW(sub_82191700) {
    rl_plume::ConstantsSent(ctx, base);
    __imp__sub_82191700(ctx, base);
}
