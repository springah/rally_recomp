// SEGA Rally Online Arcade -- the D3D9 state shadow and frame dump.
//
// RL_DUMP_FRAME="1500" or "1500,3000" or "1200:600:4" (start:step:count) writes
// rl_frames/frame_<n>.txt in the working directory for those frames (a frame is
// one D3DDevice_Swap): every draw with the state it ran under, and the clears,
// resolves, target changes and tiling brackets in between, followed by a table
// of the frame's passes. That is the frame the native renderer has to reproduce.
//
// Argument registers follow the XDK 20500 d3d9.h prototypes (r3 = device, then
// r4.. in order; a float argument takes the next FPR and still uses up a GPR
// slot). Object layouts are that header's too; the game's device structure has
// XDK 20500's offsets.

#include "rl_shadow.h"

#include <fmt/format.h>

#include <rex/logging.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace rl_shadow {
namespace {

uint32_t LoadBE32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
float LoadBEFloat(const uint8_t* p) {
    const uint32_t v = LoadBE32(p);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
bool GuestPtr(uint32_t ea) { return ea >= 0x10000u; }

struct Stream {
    uint32_t vb = 0, offset = 0, stride = 0;
};

struct State {
    uint32_t vs = 0, ps = 0, decl = 0, indices = 0;
    Stream streams[16];
    uint32_t textures[32] = {};
    uint32_t targets[4] = {};
    uint32_t depth = 0;
    bool viewport_set = false;
    uint32_t viewport[4] = {};
    float viewport_z[2] = {};
    bool scissor_set = false;
    int32_t scissor[4] = {};
    uint32_t blend[4] = {};
    std::map<int, uint32_t> render_states;                    // entry index -> value
    std::map<std::pair<int, uint32_t>, uint32_t> sampler_states;  // (entry index, sampler) -> value
};

struct Pass {
    std::string target, depth;
    uint32_t draws = 0;
    uint64_t indices = 0;
    std::set<std::pair<uint64_t, uint64_t>> shaders;
    std::string ended_by;
};

std::mutex g_mutex;
State g_state;
std::vector<uint64_t> g_dump_frames;
uint64_t g_frame = 0;
bool g_armed = false;                // the current frame is being recorded
std::vector<std::string> g_lines;    // the current frame's events, in order
std::vector<Pass> g_passes;
uint32_t g_draw_index = 0;
// Constant uploads since the last draw: "start+count" lists.
std::string g_vs_float, g_ps_float, g_vs_bool, g_ps_bool, g_direct_f4;
uint32_t g_vb_locks = 0;
// The game's D3D device structure shadows the GPU's registers and holds the
// current objects (offsets: XDK 20500's, read out of this game's own flush and
// setter code; projects/_tools/rally_d3d9_sigscan/RALLY_DEVICE_SHADOW.md). The
// renderer will read state from there at each draw; the frame dump checks those
// offsets against what the hooks saw, draw by draw.
namespace dev {
constexpr uint32_t kTextureFetch = 48 * 24;      // + 24 * sampler: 6 dwords
constexpr uint32_t kVsBools = 10112, kPsBools = 10128;
constexpr uint32_t kSurfaceInfo = 10368, kColorInfo = 10372, kDepthInfo = 10376;
constexpr uint32_t kColorMask = 10460, kStencilRefMask = 10496, kAlphaRef = 10500;
constexpr uint32_t kViewportScaleOffset = 10504;  // x scale, x offset, y scale, y offset, z scale, z offset
constexpr uint32_t kProgramCntl = 10528;
constexpr uint32_t kDepthControl = 10548, kBlendControl0 = 10552, kColorControl = 10556;
constexpr uint32_t kClipCntl = 10564, kModeCntl = 10568, kVteCntl = 10572, kRbModeControl = 10580;
constexpr uint32_t kVtxCntl = 10688, kPolyOffset = 10832;
constexpr uint32_t kDecl = 12120, kScissorEnable = 12160, kIndices = 12684, kTargets = 12688, kDepth = 12704;
constexpr uint32_t kStreams = 12708, kStrideDiv4 = 12776, kPs = 12940, kVs = 12944;
}  // namespace dev

struct Check {
    const char* what;
    uint64_t same = 0, different = 0;
    std::string first;
};
// The render-state rows can differ without the map being wrong: the XDK header
// inlines some setters, so the game also writes those device words with no call
// for a hook to see. Where they differ the device structure is the truth; it is
// what the library flushes to the GPU.
Check g_checks[] = {{"vertex shader"}, {"pixel shader"}, {"vertex declaration"}, {"index buffer"},
                    {"render target 0"}, {"depth target"}, {"stream 0 buffer"}, {"stream 0 stride"},
                    {"cull mode (setter calls only)"}, {"z enable / write / func"},
                    {"alpha test / func (setter calls only)"}, {"colour write mask"},
                    {"blend control 0"}, {"texture page in fetch constant"}};
void Compare(size_t which, uint32_t hooks, uint32_t device) {
    Check& c = g_checks[which];
    if (hooks == device) {
        c.same += 1;
    } else {
        c.different += 1;
        if (c.first.empty()) c.first = fmt::format("draw {}: hooks {:08X}, device {:08X}", g_draw_index, hooks, device);
    }
}

// Saved by Pre for Post.
thread_local uint32_t t_f4_pixel = 0, t_f4_start = 0, t_f4_count = 0;

struct Indices {
    int stream, indices, texture, decl, vs, ps, target, depth, viewport, scissor, blend;
    int draw_indexed, draw, draw_up, resolve, clear_f, begin_tiling, end_tiling, swap;
    int vs_float, ps_float, vs_bool, ps_bool, direct_f4, gpr, vb_lock, predication, query_issue;
    std::vector<bool> is_render_state, is_sampler_state;
};
const Indices& Idx() {
    static const Indices idx = [] {
        using rl_d3d9_trace::IndexOfName;
        Indices i{};
        i.stream = IndexOfName("D3DDevice_SetStreamSource");
        i.indices = IndexOfName("D3DDevice_SetIndices");
        i.texture = IndexOfName("D3DDevice_SetTexture");
        i.decl = IndexOfName("D3DDevice_SetVertexDeclaration");
        i.vs = IndexOfName("D3DDevice_SetVertexShader");
        i.ps = IndexOfName("D3DDevice_SetPixelShader");
        i.target = IndexOfName("D3DDevice_SetRenderTarget");  // _External forwards to it
        i.depth = IndexOfName("D3DDevice_SetDepthStencilSurface");
        i.viewport = IndexOfName("D3DDevice_SetViewport");
        i.scissor = IndexOfName("D3DDevice_SetScissorRect");
        i.blend = IndexOfName("D3DDevice_SetBlendState");
        i.draw_indexed = IndexOfName("D3DDevice_DrawIndexedVertices");
        i.draw = IndexOfName("D3DDevice_DrawVertices");
        i.draw_up = IndexOfName("D3DDevice_DrawVerticesUP");
        i.resolve = IndexOfName("D3DDevice_Resolve");
        i.clear_f = IndexOfName("D3DDevice_ClearF");
        i.begin_tiling = IndexOfName("D3DDevice_BeginTiling");
        i.end_tiling = IndexOfName("D3DDevice_EndTiling");
        i.swap = IndexOfName("D3DDevice_Swap");
        i.vs_float = IndexOfName("D3DDevice_SetVertexShaderConstantFN");
        i.ps_float = IndexOfName("D3DDevice_SetPixelShaderConstantFN");
        i.vs_bool = IndexOfName("D3DDevice_SetVertexShaderConstantB");
        i.ps_bool = IndexOfName("D3DDevice_SetPixelShaderConstantB");
        i.direct_f4 = IndexOfName("D3DDevice_GpuBeginShaderConstantF4");
        i.gpr = IndexOfName("D3DDevice_SetShaderGPRAllocation");
        i.vb_lock = IndexOfName("D3DVertexBuffer_Lock");
        i.predication = IndexOfName("D3DDevice_SetPredication");
        i.query_issue = IndexOfName("D3DQuery_Issue");
        const size_t n = rl_d3d9_trace::EntryCount();
        i.is_render_state.resize(n);
        i.is_sampler_state.resize(n);
        for (size_t k = 0; k < n; ++k) {
            const std::string_view name = rl_d3d9_trace::NameOf(k);
            i.is_render_state[k] = name.starts_with("D3DDevice_SetRenderState_");
            i.is_sampler_state[k] = name.starts_with("D3DDevice_SetSamplerState_");
        }
        return i;
    }();
    return idx;
}

std::vector<uint64_t> ParseFrames() {
    std::vector<uint64_t> frames;
    const char* v = std::getenv("RL_DUMP_FRAME");
    if (!v || !*v) return frames;
    const std::string text(v);
    if (text.find(':') != std::string::npos) {
        uint64_t start = 0, step = 1, count = 1;
        std::sscanf(text.c_str(), "%llu:%llu:%llu", &start, &step, &count);
        for (uint64_t i = 0; i < count && i < 64; ++i) frames.push_back(start + i * std::max<uint64_t>(step, 1));
    } else {
        size_t pos = 0;
        while (pos < text.size()) {
            frames.push_back(std::strtoull(text.c_str() + pos, nullptr, 10));
            pos = text.find(',', pos);
            if (pos == std::string::npos) break;
            ++pos;
        }
    }
    return frames;
}

// A D3DBaseTexture: resource header 0x18 bytes, MipFlush, then the GPU texture
// fetch constant (6 dwords) at +0x1C.
std::string DescribeTexture(uint32_t tex, const uint8_t* base) {
    if (!GuestPtr(tex)) return "none";
    const uint8_t* fc = base + tex + 0x1C;
    const uint32_t d1 = LoadBE32(fc + 4), d2 = LoadBE32(fc + 8), d5 = LoadBE32(fc + 20);
    const uint32_t dimension = (d5 >> 9) & 3u;
    if (dimension == 2) {
        return fmt::format("{:08X}(3D f{} {}x{}x{})", tex, d1 & 0x3Fu, (d2 & 0x7FFu) + 1, ((d2 >> 11) & 0x7FFu) + 1,
                           ((d2 >> 22) & 0x3FFu) + 1);
    }
    return fmt::format("{:08X}({} f{} {}x{})", tex, dimension == 3 ? "cube" : (dimension == 1 ? "2D" : "1D"),
                       d1 & 0x3Fu, (d2 & 0x1FFFu) + 1, ((d2 >> 13) & 0x1FFFu) + 1);
}

// A D3DSurface used as a render target: SurfaceInfo at +0x18 (MSAA in bits
// 16-17), ColorInfo / DepthInfo at +0x1C (format from bit 16), size word at
// +0x24 (width - 1 in the top 14 bits, height - 1 in the next 15).
std::string DescribeSurface(uint32_t surface, const uint8_t* base, bool depth) {
    if (!GuestPtr(surface)) return "none";
    const uint8_t* p = base + surface;
    const uint32_t info = LoadBE32(p + 0x18), fmt_word = LoadBE32(p + 0x1C), size = LoadBE32(p + 0x24);
    return fmt::format("{:08X}({}x{} f{} msaa{})", surface, (size >> 18) + 1, ((size >> 3) & 0x7FFFu) + 1,
                       depth ? (fmt_word >> 16) & 1u : (fmt_word >> 16) & 0xFu, (info >> 16) & 3u);
}

// A D3DVertexBuffer: the vertex fetch constant at +0x18 (address in the top 30
// bits of the first dword, size in words in bits 2-25 of the second).
std::string DescribeStream(const Stream& s, const uint8_t* base) {
    if (!GuestPtr(s.vb)) return "none";
    const uint32_t d0 = LoadBE32(base + s.vb + 0x18), d1 = LoadBE32(base + s.vb + 0x1C);
    return fmt::format("{:08X}@{:08X}+{}/{} size {}", s.vb, d0 & ~3u, s.offset, s.stride, ((d1 >> 2) & 0xFFFFFFu) * 4);
}

// A D3DIndexBuffer: Address at +0x18, Size at +0x1C; Common bit 31 = 32-bit.
std::string DescribeIndices(uint32_t ib, const uint8_t* base) {
    if (!GuestPtr(ib)) return "none";
    return fmt::format("{:08X}@{:08X} size {} {}", ib, LoadBE32(base + ib + 0x18), LoadBE32(base + ib + 0x1C),
                       (LoadBE32(base + ib) & 0x80000000u) ? "u32" : "u16");
}

std::string ShortName(size_t index) {
    std::string_view name = rl_d3d9_trace::NameOf(index);
    for (const std::string_view prefix : {"D3DDevice_SetRenderState_", "D3DDevice_SetSamplerState_"}) {
        if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
    }
    return std::string(name);
}

Pass& CurrentPass(const uint8_t* base) {
    if (g_passes.empty() || !g_passes.back().ended_by.empty()) {
        Pass pass;
        pass.target = DescribeSurface(g_state.targets[0], base, false);
        pass.depth = DescribeSurface(g_state.depth, base, true);
        g_passes.push_back(std::move(pass));
    }
    return g_passes.back();
}
void EndPass(const std::string& why) {
    if (!g_passes.empty() && g_passes.back().ended_by.empty()) g_passes.back().ended_by = why;
}

void AppendRange(std::string& list, uint32_t start, uint32_t count) {
    if (list.size() > 160) {
        if (!list.ends_with("...")) list += "...";
        return;
    }
    list += fmt::format("{}{}+{}", list.empty() ? "" : ",", start, count);
}

// The entry index of a named render-state setter's last value, or `fallback`.
uint32_t RenderStateOr(const char* name, uint32_t fallback) {
    const int i = rl_d3d9_trace::IndexOfName(name);
    const auto it = g_state.render_states.find(i);
    return it == g_state.render_states.end() ? fallback : it->second;
}

// Reads the device structure at a draw, checks it against the hooks, and
// returns the lines the dump adds for it.
std::string ReadDevice(uint32_t device, bool user_pointer_draw, const uint8_t* base) {
    if (!GuestPtr(device)) return {};
    const State& s = g_state;
    const uint8_t* d = base + device;
    auto reg = [d](uint32_t offset) { return LoadBE32(d + offset); };
    auto regf = [d](uint32_t offset) { return LoadBEFloat(d + offset); };

    Compare(0, s.vs, reg(dev::kVs));
    Compare(1, s.ps, reg(dev::kPs));
    Compare(2, s.decl, reg(dev::kDecl));
    Compare(4, s.targets[0], reg(dev::kTargets));
    Compare(5, s.depth, reg(dev::kDepth));
    if (!user_pointer_draw) {
        Compare(3, s.indices, reg(dev::kIndices));
        Compare(6, s.streams[0].vb, reg(dev::kStreams));
        Compare(7, s.streams[0].stride, static_cast<uint32_t>(d[dev::kStrideDiv4]) * 4);
    }
    const uint32_t depth_control = reg(dev::kDepthControl), color_control = reg(dev::kColorControl);
    if (g_state.render_states.count(rl_d3d9_trace::IndexOfName("D3DDevice_SetRenderState_CullMode"))) {
        Compare(8, RenderStateOr("D3DDevice_SetRenderState_CullMode", 0) & 7u, reg(dev::kModeCntl) & 7u);
        // z_enable bit 1, z_write_enable bit 2, zfunc bits 4-6
        Compare(9,
                ((RenderStateOr("D3DDevice_SetRenderState_ZEnable", 0) & 1u) << 1) |
                    ((RenderStateOr("D3DDevice_SetRenderState_ZWriteEnable", 0) & 1u) << 2) |
                    ((RenderStateOr("D3DDevice_SetRenderState_ZFunc", 0) & 7u) << 4),
                depth_control & 0x76u);
        // alpha_func bits 0-2, alpha_test_enable bit 3
        Compare(10,
                (RenderStateOr("D3DDevice_SetRenderState_AlphaFunc", 0) & 7u) |
                    ((RenderStateOr("D3DDevice_SetRenderState_AlphaTestEnable", 0) & 1u) << 3),
                color_control & 0xFu);
        Compare(11, RenderStateOr("D3DDevice_SetRenderState_ColorWriteEnable", 0xF) & 0xFu, reg(dev::kColorMask) & 0xFu);
    }
    Compare(12, s.blend[0], reg(dev::kBlendControl0));

    std::string line = fmt::format(
        "\n      dev depth {:08X} blend {:08X} colour {:08X} mask {:X} cull/mode {:08X} clip {:08X} vte {:08X} "
        "rbmode {:X} vtx {:X} prog {:08X} stencil {:08X} aref {:g} scissor-on {}",
        depth_control, reg(dev::kBlendControl0), color_control, reg(dev::kColorMask), reg(dev::kModeCntl),
        reg(dev::kClipCntl), reg(dev::kVteCntl), reg(dev::kRbModeControl), reg(dev::kVtxCntl), reg(dev::kProgramCntl),
        reg(dev::kStencilRefMask), regf(dev::kAlphaRef), reg(dev::kScissorEnable));
    line += fmt::format("\n      dev surface {:08X} colour info {:08X} depth info {:08X} | viewport scale/offset x {:g} {:g} "
                        "y {:g} {:g} z {:g} {:g} | poly offset {:g} {:g} | bools vs {:08X} ps {:08X}",
                        reg(dev::kSurfaceInfo), reg(dev::kColorInfo), reg(dev::kDepthInfo),
                        regf(dev::kViewportScaleOffset), regf(dev::kViewportScaleOffset + 4),
                        regf(dev::kViewportScaleOffset + 8), regf(dev::kViewportScaleOffset + 12),
                        regf(dev::kViewportScaleOffset + 16), regf(dev::kViewportScaleOffset + 20),
                        regf(dev::kPolyOffset), regf(dev::kPolyOffset + 4), reg(dev::kVsBools), reg(dev::kPsBools));
    // Per bound texture: the address modes and filters as the fetch constant in
    // the device holds them (clamp x / y / z in dword 0 bits 10-18; in dword 3
    // mag filter bits 19-20, min 21-22, mip 23-24, aniso 25-27), and whether the
    // constant's base address is the texture object's own.
    line += "\n      dev tex";
    for (uint32_t i = 0; i < 26; ++i) {
        if (!GuestPtr(s.textures[i])) continue;
        const uint8_t* fc = d + dev::kTextureFetch + 24 * i;
        const uint32_t d0 = LoadBE32(fc), d1 = LoadBE32(fc + 4), d3 = LoadBE32(fc + 12);
        // The object holds the address as the game mapped it; the device holds
        // the physical page (the low 17 bits of the 20-bit page number).
        Compare(13, (LoadBE32(base + s.textures[i] + 0x1C + 4) >> 12) & 0x1FFFFu, (d1 >> 12) & 0x1FFFFu);
        line += fmt::format(" [{}] clamp {}/{}/{} mag {} min {} mip {} aniso {}", i, (d0 >> 10) & 7u, (d0 >> 13) & 7u,
                            (d0 >> 16) & 7u, (d3 >> 19) & 3u, (d3 >> 21) & 3u, (d3 >> 23) & 3u, (d3 >> 25) & 7u);
    }
    return line;
}

void RecordDraw(const char* kind, uint32_t prim, const std::string& what, uint64_t index_count, uint32_t device,
                bool user_pointer_draw, const uint8_t* base) {
    const State& s = g_state;
    const uint64_t vs_hash = rl_d3d9_trace::ShaderHashOfObject(s.vs);
    const uint64_t ps_hash = rl_d3d9_trace::ShaderHashOfObject(s.ps);
    Pass& pass = CurrentPass(base);
    pass.draws += 1;
    pass.indices += index_count;
    pass.shaders.emplace(vs_hash, ps_hash);

    std::string line = fmt::format("#{:<4} {} prim {} {} | vs {:016x} ps {:016x} decl {:08X}", g_draw_index++, kind,
                                   prim, what, vs_hash, ps_hash, s.decl);
    line += fmt::format("\n      rt {} ds {}", DescribeSurface(s.targets[0], base, false),
                        DescribeSurface(s.depth, base, true));
    for (int i = 1; i < 4; ++i) {
        if (GuestPtr(s.targets[i])) line += fmt::format(" rt{} {}", i, DescribeSurface(s.targets[i], base, false));
    }
    if (s.viewport_set) {
        line += fmt::format(" | vp {},{} {}x{} z {:g}..{:g}", s.viewport[0], s.viewport[1], s.viewport[2],
                            s.viewport[3], s.viewport_z[0], s.viewport_z[1]);
    }
    if (s.scissor_set) {
        line += fmt::format(" | sc {},{}..{},{}", s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3]);
    }
    line += fmt::format(" | blend {:08X}", s.blend[0]);
    line += "\n      streams";
    for (int i = 0; i < 16; ++i) {
        if (GuestPtr(s.streams[i].vb)) line += fmt::format(" [{}] {}", i, DescribeStream(s.streams[i], base));
    }
    line += fmt::format(" | ib {}", DescribeIndices(s.indices, base));
    line += "\n      tex";
    for (int i = 0; i < 32; ++i) {
        if (GuestPtr(s.textures[i])) line += fmt::format(" [{}] {}", i, DescribeTexture(s.textures[i], base));
    }
    line += "\n      rs";
    for (const auto& [entry, value] : s.render_states) line += fmt::format(" {}={:X}", ShortName(entry), value);
    line += "\n      ss";
    for (const auto& [key, value] : s.sampler_states) {
        if (key.second < 32 && GuestPtr(s.textures[key.second])) {
            line += fmt::format(" {}[{}]={:X}", ShortName(key.first), key.second, value);
        }
    }
    line += ReadDevice(device, user_pointer_draw, base);
    if (!g_vs_float.empty() || !g_ps_float.empty() || !g_vs_bool.empty() || !g_ps_bool.empty() ||
        !g_direct_f4.empty() || g_vb_locks) {
        line += fmt::format("\n      since last draw: vsF [{}] psF [{}] vsB [{}] psB [{}] directF4 [{}] vb locks {}",
                            g_vs_float, g_ps_float, g_vs_bool, g_ps_bool, g_direct_f4, g_vb_locks);
    }
    g_lines.push_back(std::move(line));
}

void WriteFrame() {
    std::error_code ec;
    std::filesystem::create_directories("rl_frames", ec);
    const std::string path = fmt::format("rl_frames/frame_{}.txt", g_frame);
    std::ofstream out(path, std::ios::trunc);
    std::set<std::pair<uint64_t, uint64_t>> pairs;
    uint32_t draws = 0;
    uint64_t indices = 0;
    for (const Pass& p : g_passes) {
        pairs.insert(p.shaders.begin(), p.shaders.end());
        draws += p.draws;
        indices += p.indices;
    }
    out << fmt::format("frame {}: {} draws, {} indices in indexed draws, {} passes, {} shader pairs\n\n", g_frame, draws,
                       indices, g_passes.size(), pairs.size());
    out << "DEVICE STRUCTURE CHECK (what the hooks saw against what the device structure holds, per draw)\n";
    for (Check& c : g_checks) {
        out << fmt::format("  {:<40} same {:>6}  different {:>6}{}\n", c.what, c.same, c.different,
                           c.first.empty() ? "" : "  first: " + c.first);
        c.same = c.different = 0;
        c.first.clear();
    }
    out << "\nPASSES (a pass ends at a target change, resolve, tiling bracket or swap)\n";
    for (size_t i = 0; i < g_passes.size(); ++i) {
        const Pass& p = g_passes[i];
        out << fmt::format("  {:>3}: rt {} ds {} | {} draws, {} indices, {} shader pairs | ended by {}\n", i, p.target,
                           p.depth, p.draws, p.indices, p.shaders.size(), p.ended_by.empty() ? "?" : p.ended_by);
    }
    out << "\nEVENTS\n";
    for (const std::string& line : g_lines) out << line << '\n';
    REXLOG_WARN("rl_shadow: wrote {} ({} draws, {} passes)", path, draws, g_passes.size());
}

}  // namespace

bool Enabled() {
    static const bool on = [] {
        g_dump_frames = ParseFrames();
        return !g_dump_frames.empty();
    }();
    return on;
}

void Pre(size_t index, const PPCContext& ctx, const uint8_t* base) {
    if (!Enabled()) return;
    const Indices& x = Idx();
    const int i = static_cast<int>(index);
    std::lock_guard<std::mutex> lock(g_mutex);
    State& s = g_state;

    // State setters: always tracked, so a recorded frame starts from the right state.
    if (i == x.stream) {
        // (device, stream, vertex buffer, offset, stride, pending mask)
        if (ctx.r4.u32 < 16) s.streams[ctx.r4.u32] = {ctx.r5.u32, ctx.r6.u32, ctx.r7.u32};
    } else if (i == x.indices) {
        s.indices = ctx.r4.u32;
    } else if (i == x.texture) {
        // (device, sampler, texture, pending mask)
        if (ctx.r4.u32 < 32) s.textures[ctx.r4.u32] = ctx.r5.u32;
    } else if (i == x.decl) {
        s.decl = ctx.r4.u32;
    } else if (i == x.vs) {
        s.vs = ctx.r4.u32;
    } else if (i == x.ps) {
        s.ps = ctx.r4.u32;
    } else if (i == x.target) {
        // (device, index, surface)
        if (ctx.r4.u32 < 4) s.targets[ctx.r4.u32] = ctx.r5.u32;
        if (g_armed) {
            EndPass("target change");
            g_lines.push_back(fmt::format("SET TARGET {} {}", ctx.r4.u32, DescribeSurface(ctx.r5.u32, base, false)));
        }
    } else if (i == x.depth) {
        s.depth = ctx.r4.u32;
        if (g_armed) {
            EndPass("depth target change");
            g_lines.push_back(fmt::format("SET DEPTH {}", DescribeSurface(ctx.r4.u32, base, true)));
        }
    } else if (i == x.viewport) {
        if (GuestPtr(ctx.r4.u32)) {
            const uint8_t* p = base + ctx.r4.u32;
            for (int k = 0; k < 4; ++k) s.viewport[k] = LoadBE32(p + 4 * k);
            s.viewport_z[0] = LoadBEFloat(p + 16);
            s.viewport_z[1] = LoadBEFloat(p + 20);
            s.viewport_set = true;
        }
    } else if (i == x.scissor) {
        if (GuestPtr(ctx.r4.u32)) {
            for (int k = 0; k < 4; ++k) s.scissor[k] = static_cast<int32_t>(LoadBE32(base + ctx.r4.u32 + 4 * k));
            s.scissor_set = true;
        }
    } else if (i == x.blend) {
        // (device, render target index, blend state packed in a dword)
        if (ctx.r4.u32 < 4) s.blend[ctx.r4.u32] = ctx.r5.u32;
    } else if (index < x.is_render_state.size() && x.is_render_state[index]) {
        s.render_states[i] = ctx.r4.u32;  // (device, value)
    } else if (index < x.is_sampler_state.size() && x.is_sampler_state[index]) {
        s.sampler_states[{i, ctx.r4.u32}] = ctx.r5.u32;  // (device, sampler, value)
    }

    if (i == x.direct_f4) {
        // (device, pixel shader?, start register, count) -> pointer the game fills.
        t_f4_pixel = ctx.r4.u32;
        t_f4_start = ctx.r5.u32;
        t_f4_count = ctx.r6.u32;
    }

    if (i == x.swap) {
        if (g_armed) {
            EndPass("swap");
            g_lines.push_back(fmt::format("SWAP front buffer {}", DescribeTexture(ctx.r4.u32, base)));
            WriteFrame();
        }
        g_frame += 1;
        g_armed = std::find(g_dump_frames.begin(), g_dump_frames.end(), g_frame) != g_dump_frames.end();
        g_lines.clear();
        g_passes.clear();
        g_draw_index = 0;
        return;
    }
    if (!g_armed) return;

    if (i == x.vs_float) {
        AppendRange(g_vs_float, ctx.r4.u32, ctx.r6.u32);  // (device, start, data, count)
    } else if (i == x.ps_float) {
        AppendRange(g_ps_float, ctx.r4.u32, ctx.r6.u32);
    } else if (i == x.vs_bool) {
        AppendRange(g_vs_bool, ctx.r4.u32, ctx.r6.u32);
    } else if (i == x.ps_bool) {
        AppendRange(g_ps_bool, ctx.r4.u32, ctx.r6.u32);
    } else if (i == x.direct_f4) {
        AppendRange(g_direct_f4, ctx.r5.u32 + (ctx.r4.u32 ? 1000 : 0), ctx.r6.u32);  // 1000+ = pixel shader
    } else if (i == x.vb_lock) {
        g_vb_locks += 1;
    } else if (i == x.draw_indexed || i == x.draw || i == x.draw_up) {
        if (i == x.draw_indexed) {
            // (device, type, base vertex, start index, index count)
            RecordDraw("DrawIndexed", ctx.r4.u32,
                       fmt::format("base {} start {} count {}", ctx.r5.s32, ctx.r6.u32, ctx.r7.u32), ctx.r7.u32,
                       ctx.r3.u32, false, base);
        } else if (i == x.draw) {
            // (device, type, start vertex, vertex count)
            RecordDraw("Draw       ", ctx.r4.u32, fmt::format("start {} count {}", ctx.r5.u32, ctx.r6.u32), 0,
                       ctx.r3.u32, false, base);
        } else {
            // (device, type, vertex count, data, stride)
            RecordDraw("DrawUP     ", ctx.r4.u32,
                       fmt::format("count {} data {:08X} stride {}", ctx.r5.u32, ctx.r6.u32, ctx.r7.u32), 0,
                       ctx.r3.u32, true, base);
        }
        g_vs_float.clear();
        g_ps_float.clear();
        g_vs_bool.clear();
        g_ps_bool.clear();
        g_direct_f4.clear();
        g_vb_locks = 0;
    } else if (i == x.resolve) {
        // (device, flags, source rect, destination texture, destination point, level, slice, ...)
        std::string rect = "whole";
        if (GuestPtr(ctx.r5.u32)) {
            const uint8_t* p = base + ctx.r5.u32;
            rect = fmt::format("{},{}..{},{}", LoadBE32(p), LoadBE32(p + 4), LoadBE32(p + 8), LoadBE32(p + 12));
        }
        EndPass(fmt::format("resolve -> {}", DescribeTexture(ctx.r6.u32, base)));
        g_lines.push_back(fmt::format("RESOLVE flags {:08X} rect {} -> {} level {} slice {}", ctx.r4.u32, rect,
                                      DescribeTexture(ctx.r6.u32, base), ctx.r8.u32, ctx.r9.u32));
    } else if (i == x.clear_f) {
        // (device, flags, rect, colour, z in f1, stencil)
        std::string colour = "-";
        if (GuestPtr(ctx.r6.u32)) {
            const uint8_t* p = base + ctx.r6.u32;
            colour = fmt::format("{:g},{:g},{:g},{:g}", LoadBEFloat(p), LoadBEFloat(p + 4), LoadBEFloat(p + 8),
                                 LoadBEFloat(p + 12));
        }
        g_lines.push_back(fmt::format("CLEAR flags {:X} colour {} z {:g} stencil {}", ctx.r4.u32, colour, ctx.f1.f64,
                                      ctx.r8.u32));
    } else if (i == x.begin_tiling) {
        // (device, flags, count, tile rects, clear colour, clear z in f1, clear stencil)
        std::string rects;
        if (GuestPtr(ctx.r6.u32)) {
            for (uint32_t k = 0; k < ctx.r5.u32 && k < 8; ++k) {
                const uint8_t* p = base + ctx.r6.u32 + 16 * k;
                rects += fmt::format(" {},{}..{},{}", LoadBE32(p), LoadBE32(p + 4), LoadBE32(p + 8), LoadBE32(p + 12));
            }
        }
        EndPass("begin tiling");
        g_lines.push_back(fmt::format("BEGIN TILING flags {:X} tiles {}:{}", ctx.r4.u32, ctx.r5.u32, rects));
    } else if (i == x.end_tiling) {
        // (device, resolve flags, resolve rects, destination texture, ...)
        EndPass(fmt::format("end tiling -> {}", DescribeTexture(ctx.r6.u32, base)));
        g_lines.push_back(fmt::format("END TILING resolve flags {:X} -> {}", ctx.r4.u32,
                                      DescribeTexture(ctx.r6.u32, base)));
    } else if (i == x.predication) {
        g_lines.push_back(fmt::format("SET PREDICATION {:X}", ctx.r4.u32));
    } else if (i == x.query_issue) {
        g_lines.push_back(fmt::format("QUERY ISSUE query {:08X} flags {:X}", ctx.r3.u32, ctx.r4.u32));
    } else if (i == x.gpr) {
        g_lines.push_back(fmt::format("SET GPR ALLOCATION flags {:X} vs {} ps {}", ctx.r4.u32, ctx.r5.u32, ctx.r6.u32));
    }
}

void Post(size_t index, const PPCContext& ctx, const uint8_t* /*base*/) {
    if (!Enabled()) return;
    const Indices& x = Idx();
    if (static_cast<int>(index) != x.direct_f4) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_armed) {
        g_lines.push_back(fmt::format("DIRECT CONSTANTS {} start {} count {} -> written by the game at {:08X}",
                                      t_f4_pixel ? "pixel" : "vertex", t_f4_start, t_f4_count, ctx.r3.u32));
    }
}

}  // namespace rl_shadow
