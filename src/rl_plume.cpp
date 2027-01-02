// The native renderer. See rl_plume.h.
//
// Built up in steps (docs/NOTES_native_renderer_plan.md). What is here so far:
//   - the device, the queue and a swap chain on the application's window;
//   - the game's shaders, translated ahead of time (scripts/build_shader_cache.py
//     writes rally_shaders.bin; the game reads it from its cache folder, or
//     beside the executable) and looked up by the hash
//     of the container the game hands to CreateVertexShader / CreatePixelShader;
//   - draws: DrawVerticesUP, DrawVertices and DrawIndexedVertices (triangle
//     lists, strips and fans, rectangle and quad lists), with the state read
//     from the D3D device structure at the call: shaders, vertex declaration
//     and streams, index buffer, blend, depth, viewport, the textures in the
//     fetch constants, and the float constants, including the ones the game
//     writes straight into the command stream;
//   - render targets, one for each place and shape in the console's video
//     memory the game draws to, and resolves as copies into host textures that
//     later draws sample;
//   - the picture the game resolves into its front buffer, drawn into the
//     window at every Swap.
//   - stencil: the game's stencil state on its draws, and the stencil values in
//     the 8888 view of resolved depth that its final composite reads;
//   - the GPU runs a frame while the game makes the next one, and vertex and
//     index buffers the game is not rewriting are converted once and kept.
// Not here yet: queries, depth-only passes, a frame size other than the console's.
//
// The way plume is driven (which objects come from the queue, the semaphores a
// Vulkan acquire and present need, a swap chain that is born empty, the binding
// model of XenosRecomp's shaders) and the Xbox 360 decoding (texture tiling,
// fetch constants, blend and depth words) are taken from daytona_recomp's
// src/dt_plume.cpp, where each was established.

#include "rl_plume.h"

#include "rl_aspect.h"
#include "rl_blit_blobs.h"
#include "rl_device.h"
#include "rl_frame_rate.h"
#include "rl_hud.h"
#include "rl_plume_surface.h"
#include "rl_profile.h"
#include "rl_shader_build.h"
#include "rl_guest_mem.h"
#include "rl_imgui_blobs.h"
#include "rl_shadow.h"   // rl_d3d9_trace's lookups
#include "rl_wheel.h"    // StopForces

#include <ports_menu_files/self_update.h>   // BoxesOff

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/process_exit.h>
#include <rex/ppc/context.h>
#include <rex/system.h>   // the message box of EndWithMessage, where there is no Windows
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>
#include <rex/ui/presenter.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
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

#ifdef __linux__
// The window is the SDK's, an SDL3 window; plume wants the X11 pair behind it
// (its Linux RenderWindow is declared in Xlib types, which its headers bring).
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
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
constexpr plume::RenderFormat kDepthFormat = plume::RenderFormat::D32_FLOAT_S8_UINT;
// Sizes of the descriptor arrays the translated shaders declare.
constexpr uint32_t kTextureHeapSize = 4096;
constexpr uint32_t kSamplerHeapSize = 512;   // plume has 1024 sampler descriptors in all on D3D12
constexpr uint64_t kArenaChunkBytes = 4u << 20;

constexpr uint32_t kSpecR11G11B10Normal = 1u << 0;
constexpr uint32_t kSpecAlphaTest = 1u << 1;

// ---------------------------------------------------------------- small helpers

uint32_t LoadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t LoadBE16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
uint64_t LoadBE64(const uint8_t* p) { return (uint64_t(LoadBE32(p)) << 32) | LoadBE32(p + 4); }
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

// Where a frame's time goes, added up between reports.
enum Timed : uint32_t { kTimeDraw, kTimeLookup, kTimeTargets, kTimeIndices, kTimeVertices, kTimeConstants, kTimeTextures,
                        kTimeRecord, kTimeSwapSubmit, kTimeSwapWait, kTimePresent, kTimedCount };
const char* const kTimedNames[kTimedCount] = {"draws", "lookups", "targets", "indices", "vertices", "constants", "textures",
                                              "recording", "submit", "waiting for the GPU", "present"};
double g_ms[kTimedCount] = {};
// One frame in 32 is timed. A race frame has some 3,600 draws with eight
// timed parts each: reading the clock that often was 5 percent of the frame
// thread by itself (the profile of 2026-12-22). RL_PLUME_TIME_ALL=1 times
// every frame.
bool g_timing_now = true;
uint64_t g_timed_frames = 0;
struct ScopedTime {
    explicit ScopedTime(Timed what) : what_(what), on_(g_timing_now) {
        if (on_) t0_ = std::chrono::steady_clock::now();
    }
    ~ScopedTime() {
        if (on_) g_ms[what_] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0_).count();
    }
    Timed what_;
    bool on_;
    std::chrono::steady_clock::time_point t0_;
};

std::atomic<bool> g_enabled{false};
// The renderer's lock, taken at every call the game makes that the renderer
// handles (some 30,000 a frame) and almost never contended. std::mutex cost 3
// percent of the frame thread there (the profile of 2026-12-22); on Windows
// this is the system's slim lock used directly.
#ifdef _WIN32
class RendererMutex {
public:
    void lock() { AcquireSRWLockExclusive(&lock_); }
    void unlock() { ReleaseSRWLockExclusive(&lock_); }
    bool try_lock() { return TryAcquireSRWLockExclusive(&lock_) != 0; }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
};
#else
using RendererMutex = std::mutex;
#endif
RendererMutex g_mutex;

bool g_init_attempted = false;
bool g_init_ok = false;
const char* g_backend = "none";
plume::RenderShaderFormat g_shader_format = plume::RenderShaderFormat::UNKNOWN;

std::unique_ptr<plume::RenderInterface> g_interface;
std::unique_ptr<plume::RenderDevice> g_device;
std::unique_ptr<plume::RenderCommandQueue> g_queue;
// Two frames' worth of everything a frame owns: the one being recorded, and the
// one before it, which the GPU may still be running (see SwapLocked).
uint32_t g_slot = 0;
std::unique_ptr<plume::RenderCommandList> g_cmds[2];
plume::RenderCommandList* g_cmd = nullptr;                // the frame being recorded
std::unique_ptr<plume::RenderCommandFence> g_fences[2];
bool g_fence_pending[2] = {false, false};                 // submitted and not yet waited for
std::unique_ptr<plume::RenderCommandList> g_upload_cmd;   // start-up work, run at once
// Texture uploads of the frame being recorded: one list for each frame set,
// run just before that frame's own list.
std::unique_ptr<plume::RenderCommandList> g_upload_cmds[2];
bool g_upload_open[2] = {false, false};
std::unique_ptr<plume::RenderCommandFence> g_upload_fence;
// One pair for each frame set: a frame's pair is in use until that frame has run.
std::unique_ptr<plume::RenderCommandSemaphore> g_acquire_sems[2];
std::unique_ptr<plume::RenderCommandSemaphore> g_render_sems[2];
std::unique_ptr<plume::RenderSwapChain> g_swapchain;
std::vector<std::unique_ptr<plume::RenderFramebuffer>> g_backbuffer_fbs;
bool g_swapchain_warned = false;
// Why the next swap chain is made, and the tries in a row in which the window gave no
// surface, or no swap chain on it.
const char* g_swapchain_reason = "first frame";
uint32_t g_swapchain_refused = 0;
// [Display] vsync from rally.ini: a picture without tearing. It may change while
// the game runs (FollowVsyncSetting). (RL_PLUME_VSYNC=0 / 1 overrides it, as a
// test.)
std::atomic<bool> g_vsync_request{true};
bool g_swapchain_tear_free = true;   // how g_swapchain presents: the setting as it was taken up
std::atomic<VsyncGives> g_vsync_gives{VsyncGives::kWhatItSays};   // EnsureSwapchain
// The window is on another screen than when the swap chain was made (WindowIsOn).
std::atomic<bool> g_screen_changed{false};
std::atomic<bool> g_test_screen_moved{false};   // RL_TEST_OTHER_SCREEN
bool TearFreePresent() {
    static const int forced = [] {
        const char* v = std::getenv("RL_PLUME_VSYNC");
        return v == nullptr ? -1 : std::atoi(v) != 0 ? 1 : 0;
    }();
    return forced >= 0 ? forced != 0 : g_vsync_request.load(std::memory_order_relaxed);
}
// The window as the swap chain has it, in pixels, for the settings menu.
std::atomic<uint32_t> g_window_w_shown{0}, g_window_h_shown{0};

// The window the picture goes into: the SDK's own. On Windows its handle is
// handed over (SetHostWindow); on Linux it is found (HaveWindow).
#ifdef _WIN32
HWND g_window = nullptr;
bool HaveWindow() { return g_window != nullptr; }
#elif defined(__linux__)
plume::RenderWindow g_window{};
bool g_window_said = false;

// As daytona_recomp does it. The SDK's window object gives no handle on Linux,
// but SDL keeps its own list and this process has one window. Under gamescope
// (a Steam Deck) and under WSLg SDL is on XWayland, so the window has an X11
// id; on a session that is Wayland only it has none and nothing can be shown.
// Asked again every frame until it works: at the first frame the window may
// not be there yet.
bool HaveWindow() {
    if (g_window.window != 0) return true;
    int count = 0;
    SDL_Window** windows = SDL_GetWindows(&count);
    if (windows == nullptr || count < 1) {
        SDL_free(windows);
        return false;
    }
    SDL_PropertiesID props = SDL_GetWindowProperties(windows[0]);
    SDL_free(windows);
    auto* display = static_cast<Display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    const auto xwindow = static_cast<Window>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    if (display == nullptr || xwindow == 0) {
        if (!g_window_said) {
            g_window_said = true;
            REXLOG_WARN("rl_plume: the window has no X11 id (a Wayland-only session); the native renderer needs "
                        "X11 or XWayland to show its picture");
        }
        return false;
    }
    // A connection of the renderer's own: SDL's belongs to its event thread,
    // and two threads on one Xlib connection gave daytona_recomp a window that
    // measured 0x0 for good on a Steam Deck.
    Display* own = XOpenDisplay(nullptr);
    g_window.display = own != nullptr ? own : display;
    g_window.window = xwindow;
    REXLOG_WARN("rl_plume: presenting into the application's X11 window ({:#x})", uint64_t(xwindow));
    return true;
}
#else
bool HaveWindow() { return false; }
#endif
std::atomic<int> g_scale_request{1};   // the internal resolution: 1 to 6, 0 = the window's own size
// The picture's shape (rl_aspect.cpp): the game's camera has it, and every
// picture is made wider than its lines alone would make it by the same factor
// (see HostX). g_wide_w x g_wide_h is the host size of a picture the game makes
// 1280x720: that times the internal resolution at 16:9, or the largest picture
// of the shape that fits the window (WantedFrame).
float g_aspect = 16.0f / 9.0f;
uint32_t g_wide_w = 1280, g_wide_h = 720;
bool g_window_sized = false;   // the internal resolution in force is the window's
std::atomic<int> g_aniso_request{-1};  // anisotropic filtering: -1 the game's, 0 none, else 2 to 16
std::atomic<bool> g_gamma_ramp_request{true};   // [Graphics] gamma_ramp (see PrepareGammaRamp)
std::atomic<uint32_t> g_aa_request{1};   // [Graphics] antialiasing: samples a pixel, 1 = off (see "antialiasing")
uint32_t AskedSamples();
void TakeAntialiasing(uint32_t asked);

bool g_frame_open = false;   // g_cmd is between begin() and end()
bool g_in_tiling = false;    // between the game's BeginTiling and EndTiling
uint32_t g_tiling_w = 0, g_tiling_h = 0;   // the frame the bracket's tiles cover
// Textures replaced while a frame that may still use them is being recorded.
std::vector<std::unique_ptr<plume::RenderTexture>> g_retired[2];
std::vector<std::unique_ptr<plume::RenderBuffer>> g_retired_buffers[2];
std::vector<std::unique_ptr<plume::RenderDescriptorSet>> g_retired_sets[2];
std::vector<std::unique_ptr<plume::RenderFramebuffer>> g_retired_fbs[2];

std::unique_ptr<plume::RenderPipelineLayout> g_pipeline_layout;
std::unique_ptr<plume::RenderDescriptorSet> g_texture_set;     // 2D textures
std::unique_ptr<plume::RenderDescriptorSet> g_texture3d_set;   // volume textures
std::unique_ptr<plume::RenderDescriptorSet> g_cube_set;        // cube textures
std::unique_ptr<plume::RenderDescriptorSet> g_sampler_set;
bool g_resources_tried = false;
bool g_resources_ok = false;

uint64_t g_swaps = 0;
uint64_t g_presents = 0;

// What happened to the draws since the last report.
enum Outcome : uint32_t {
    kDrawn,
    kNoTarget,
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
    "no render target",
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
    int begin_tiling = -1, end_tiling = -1, create_decl = -1, resolve = -1;
    int vs_float = -1, ps_float = -1, direct_f4 = -1, vb_lock = -1;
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
        i.resolve = IndexOfName("D3DDevice_Resolve");
        i.vs_float = IndexOfName("D3DDevice_SetVertexShaderConstantFN");
        i.ps_float = IndexOfName("D3DDevice_SetPixelShaderConstantFN");
        i.direct_f4 = IndexOfName("D3DDevice_GpuBeginShaderConstantF4");
        i.vb_lock = IndexOfName("D3DVertexBuffer_Lock");
        return i;
    }();
    return x;
}

// ---------------------------------------------------------------- the shaders
//
// A translated shader is kept in rally_shaders.bin in the cache folder (see
// ShaderFilePath), by the hash of the game's container. The file is made from the game's own data,
// so it is not shipped: a shader the file does not have is translated and
// compiled here the first time the game creates it (rl_shader_build.cpp), on
// threads of its own, and the file is written again when they are done.
// scripts/build_shader_cache.py makes the same file ahead of time.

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
    uint16_t instruction, swizzle;
    uint16_t divisor;   // the fetch reads record (vertex number / divisor); 0 = an index not understood
};
#pragma pack(pop)
static_assert(sizeof(FileHeader) == 32 && sizeof(FileEntry) == 40 && sizeof(FileVariant) == 12 &&
              sizeof(FileElement) == 8);

// One shader, as the file has it. A record is never changed once it is made: a
// shader that gains its other form (DXIL after SPIR-V) gets a new record.
struct ShaderRecord {
    uint64_t hash = 0;
    uint32_t flags = 0, spec_mask = 0;
    std::vector<uint8_t> spirv;                                    // smol-v, or plain with kFlagPlainSpirv
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> dxil;   // one for each value of the switches
    std::vector<FileElement> elements;
};
constexpr uint32_t kFlagPlainSpirv = 8;
constexpr uint32_t kFlagVertexNumber = 16;   // the vertex shader has the input VERTEXNUMBER
// 2: the vertex number and the fetch divisors (the dust's shaders need both). A
// file of another version is not read, so every shader is built again once.
constexpr uint32_t kShaderFileVersion = 2;

// The game thread's view (under g_mutex): the records it has taken so far.
std::unordered_map<uint64_t, const ShaderRecord*> g_entry_by_hash;

// Shared with the builder threads, under g_shaders_mutex. The builders never
// take the renderer's g_mutex, so a draw may wait for one while holding it.
std::mutex g_shaders_mutex;
std::condition_variable g_shaders_cv;
std::vector<std::unique_ptr<ShaderRecord>> g_all_records;         // every record made, kept until shutdown
std::unordered_map<uint64_t, const ShaderRecord*> g_latest;       // the newest record of each shader
std::vector<const ShaderRecord*> g_arrived;                       // not yet taken by the game thread
std::unordered_map<uint64_t, std::vector<uint8_t>> g_containers;  // what the game has created, by hash
std::deque<uint64_t> g_build_queue;
std::set<uint64_t> g_build_queued, g_building, g_build_failed;
uint64_t g_wanted_now = 0;   // a draw is waiting for this one: it goes first
bool g_file_loaded = false, g_builders_started = false, g_builders_stop = false, g_shaders_dirty = false;
bool g_compiler_usable = false;   // decided once, in StartShaderBuilders
std::vector<std::thread> g_builders;
uint32_t g_built_count = 0, g_build_total = 0;
std::chrono::steady_clock::time_point g_build_began;

// The shader file lives in the cache folder ([Storage] cache_path, "cache"
// beside the executable by default; SetShaderFileFolder), so a game in a folder
// it cannot write still keeps its shaders when the cache is pointed elsewhere.
// A file beside the executable (where earlier builds kept it) is still read when
// the cache has none; new work then goes to the cache folder.
std::filesystem::path g_shader_folder;   // set before the game starts
std::atomic<bool> g_shader_save_warned{false};   // the "could not be saved" line, said once

std::filesystem::path ShaderFilePath() {
    return (g_shader_folder.empty() ? rex::filesystem::GetExecutableFolder() : g_shader_folder) / "rally_shaders.bin";
}
std::filesystem::path OldShaderFilePath() { return rex::filesystem::GetExecutableFolder() / "rally_shaders.bin"; }

// A start problem only the player can fix, where the game would otherwise go on
// in a black window with the reason in the log alone: one message box that says
// what is missing and what to do, then the program ends. The process ends the
// way closing the window ends it (the SDK's FlushAndEndProcess), so nothing waits on the
// renderer's lock this thread holds.
[[noreturn]] void EndWithMessage(const std::string& text) {
    std::string flat = text;
    std::replace(flat.begin(), flat.end(), '\n', ' ');
    REXLOG_ERROR("rl_plume: {}", flat);
    rl_wheel::StopForces();
    rex::FlushLogging();
    if (pmenu::update::BoxesOff()) {   // a run nobody watches (ports_menu_files/self_update.h)
        std::fprintf(stderr, "message box (not shown): %s\n", flat.c_str());
        rex::FlushAndEndProcess(1);
    }
#ifdef _WIN32
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring wide(size_t(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), n);
    MessageBoxW(nullptr, wide.c_str(), L"SEGA Rally Online Arcade", MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
#else
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, text);
#endif
    rex::FlushAndEndProcess(1);
}

bool HasFormFor(const ShaderRecord& r, bool spirv) { return spirv ? !r.spirv.empty() : !r.dxil.empty(); }

// Holding g_shaders_mutex.
void AddRecordLocked(std::unique_ptr<ShaderRecord> record) {
    g_latest[record->hash] = record.get();
    g_arrived.push_back(record.get());
    g_all_records.push_back(std::move(record));
}

// Holding g_shaders_mutex. Reads rally_shaders.bin into records, once.
void LoadShaderFileLocked() {
    if (g_file_loaded) return;
    g_file_loaded = true;
    std::filesystem::path path = ShaderFilePath();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && OldShaderFilePath() != path &&
        std::filesystem::exists(OldShaderFilePath(), ec)) {
        // A developer's file from before the cache folder: read it; what is
        // built from here on is written to the cache folder.
        REXLOG_WARN("rl_plume: no shader file in {} yet; reading the one beside the executable",
                    rex::path_to_utf8(path.parent_path()));
        path = OldShaderFilePath();
    }
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        REXLOG_WARN("rl_plume: {} is not there yet", rex::path_to_utf8(path));
        return;
    }
    const std::streamsize size = in.tellg();
    in.seekg(0);
    std::vector<uint8_t> file(size_t(std::max<std::streamsize>(size, 0)));
    in.read(reinterpret_cast<char*>(file.data()), size);
    const auto* h = reinterpret_cast<const FileHeader*>(file.data());
    const uint64_t tables = sizeof(FileHeader) + uint64_t(sizeof(FileEntry)) * (size >= 32 ? h->entry_count : 0) +
                            uint64_t(sizeof(FileVariant)) * (size >= 32 ? h->variant_count : 0) +
                            uint64_t(sizeof(FileElement)) * (size >= 32 ? h->element_count : 0);
    if (size < 32 || std::memcmp(h->magic, "RLSC", 4) != 0 || h->version != kShaderFileVersion || tables > uint64_t(size)) {
        REXLOG_WARN("rl_plume: {} is not a shader file this build reads; it will be made again", path.string());
        return;
    }
    const auto* entries = reinterpret_cast<const FileEntry*>(file.data() + sizeof(FileHeader));
    const auto* variants = reinterpret_cast<const FileVariant*>(entries + h->entry_count);
    const auto* elements = reinterpret_cast<const FileElement*>(variants + h->variant_count);
    auto inside = [&](uint64_t offset, uint64_t bytes) { return offset + bytes <= uint64_t(size); };
    uint32_t taken = 0;
    for (uint32_t i = 0; i < h->entry_count; ++i) {
        const FileEntry& e = entries[i];
        if (uint64_t(e.first_variant) + e.variant_count > h->variant_count ||
            uint64_t(e.first_element) + e.element_count > h->element_count || !inside(e.spirv_offset, e.spirv_size)) {
            continue;
        }
        auto record = std::make_unique<ShaderRecord>();
        record->hash = e.hash;
        record->flags = e.flags;
        record->spec_mask = e.spec_mask;
        record->spirv.assign(file.data() + e.spirv_offset, file.data() + e.spirv_offset + e.spirv_size);
        bool whole = true;
        for (uint32_t k = 0; k < e.variant_count; ++k) {
            const FileVariant& v = variants[e.first_variant + k];
            if (!inside(v.dxil_offset, v.dxil_size)) {
                whole = false;
                break;
            }
            record->dxil.emplace_back(
                v.spec, std::vector<uint8_t>(file.data() + v.dxil_offset, file.data() + v.dxil_offset + v.dxil_size));
        }
        if (!whole) continue;
        record->elements.assign(elements + e.first_element, elements + e.first_element + e.element_count);
        AddRecordLocked(std::move(record));
        ++taken;
    }
    REXLOG_WARN("rl_plume: {} translated shaders loaded ({} KB)", taken, size / 1024);
}

// Writes the file from these records (the newest of each shader), through a
// temporary file so a crash part of the way leaves the old one.
void SaveShaderFile(std::vector<const ShaderRecord*> records) {
    std::sort(records.begin(), records.end(), [](const ShaderRecord* a, const ShaderRecord* b) { return a->hash < b->hash; });
    uint32_t variant_count = 0, element_count = 0;
    for (const ShaderRecord* r : records) {
        variant_count += uint32_t(r->dxil.size());
        element_count += uint32_t(r->elements.size());
    }
    std::vector<FileEntry> entries;
    std::vector<FileVariant> variants;
    std::vector<FileElement> elements;
    std::vector<uint8_t> data;
    const uint64_t data_start = sizeof(FileHeader) + sizeof(FileEntry) * records.size() +
                                sizeof(FileVariant) * uint64_t(variant_count) + sizeof(FileElement) * uint64_t(element_count);
    auto put = [&](const std::vector<uint8_t>& blob) {
        const uint64_t offset = data_start + data.size();
        data.insert(data.end(), blob.begin(), blob.end());
        while (data.size() % 4 != 0) data.push_back(0);
        return uint32_t(offset);
    };
    for (const ShaderRecord* r : records) {
        FileEntry e{};
        e.hash = r->hash;
        e.flags = r->flags;
        e.spec_mask = r->spec_mask;
        e.spirv_offset = put(r->spirv);
        e.spirv_size = uint32_t(r->spirv.size());
        e.first_variant = uint32_t(variants.size());
        e.variant_count = uint32_t(r->dxil.size());
        for (const auto& [spec, blob] : r->dxil) variants.push_back(FileVariant{spec, put(blob), uint32_t(blob.size())});
        e.first_element = uint32_t(elements.size());
        e.element_count = uint32_t(r->elements.size());
        elements.insert(elements.end(), r->elements.begin(), r->elements.end());
        entries.push_back(e);
    }
    if (data_start + data.size() > 0xFFFFFFFFull) return;   // the offsets are 32 bits
    FileHeader h{};
    std::memcpy(h.magic, "RLSC", 4);
    h.version = kShaderFileVersion;
    h.entry_count = uint32_t(entries.size());
    h.variant_count = uint32_t(variants.size());
    h.element_count = uint32_t(elements.size());
    const std::filesystem::path path = ShaderFilePath();
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    // A file that cannot be written costs the next start the same build again,
    // nothing more: the shaders stay in memory for this run. Said once.
    std::error_code ec;
    const auto could_not = [&](const std::string& why) {
        std::filesystem::remove(temporary, ec);
        if (g_shader_save_warned.exchange(true)) return;
        REXLOG_ERROR("rl_plume: the translated shaders could not be saved to {} ({}). The game goes on with "
                     "them in memory, but the next start has to build them again. Point [Storage] cache_path "
                     "in rally.ini at a folder that can be written.",
                     rex::path_to_utf8(path), why);
    };
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        could_not("its folder could not be made: " + ec.message());
        return;
    }
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            could_not("the folder cannot be written");
            return;
        }
        out.write(reinterpret_cast<const char*>(&h), sizeof(h));
        out.write(reinterpret_cast<const char*>(entries.data()), std::streamsize(entries.size() * sizeof(FileEntry)));
        out.write(reinterpret_cast<const char*>(variants.data()), std::streamsize(variants.size() * sizeof(FileVariant)));
        out.write(reinterpret_cast<const char*>(elements.data()), std::streamsize(elements.size() * sizeof(FileElement)));
        out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
        if (!out) {
            out.close();
            could_not("the write failed; is the disk full?");
            return;
        }
    }
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        could_not("the new file could not take the old one's place: " + ec.message());
        return;
    }
    REXLOG_WARN("rl_plume: {} shaders written to {} ({} KB)", records.size(), rex::path_to_utf8(path),
                (data_start + data.size()) / 1024);
}

// Holding g_shaders_mutex. Puts the shader in the queue when it can and must be
// built: the game has created it, the renderer knows which form it needs, the
// compiler is here, and the newest record does not have that form.
void QueueIfNeededLocked(uint64_t hash) {
    if (!g_builders_started || !g_compiler_usable) return;
    if (g_containers.find(hash) == g_containers.end()) return;
    if (g_build_queued.count(hash) != 0 || g_building.count(hash) != 0 || g_build_failed.count(hash) != 0) return;
    const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
    const auto it = g_latest.find(hash);
    if (it != g_latest.end() && HasFormFor(*it->second, spirv)) return;
    if (g_build_queue.empty() && g_building.empty()) {
        g_build_began = std::chrono::steady_clock::now();
        g_built_count = g_build_total = 0;
    }
    g_build_queue.push_back(hash);
    g_build_queued.insert(hash);
    ++g_build_total;
    g_shaders_cv.notify_all();
}

void BuilderThread() {
    std::unique_lock<std::mutex> lock(g_shaders_mutex);
    for (;;) {
        g_shaders_cv.wait(lock, [] { return g_builders_stop || !g_build_queue.empty(); });
        if (g_builders_stop) return;
        // The one a draw is waiting for first, else the oldest.
        uint64_t hash = g_build_queue.front();
        if (g_wanted_now != 0 && g_build_queued.count(g_wanted_now) != 0) hash = g_wanted_now;
        g_build_queue.erase(std::find(g_build_queue.begin(), g_build_queue.end(), hash));
        g_build_queued.erase(hash);
        g_building.insert(hash);
        const std::vector<uint8_t> container = g_containers[hash];
        const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
        lock.unlock();

        rl_shader_build::Built built;
        std::string error;
        const bool ok = rl_shader_build::Build(container.data(), container.size(), spirv, !spirv, built, error);
        // SPIR-V is kept smol-v encoded, as the script's file has it (a third of the size).
        smolv::ByteArray encoded;
        const bool smol = ok && spirv &&
                          smolv::Encode(built.spirv.data(), built.spirv.size(), encoded, smolv::kEncodeFlagStripDebugInfo);

        lock.lock();
        if (ok) {
            auto record = std::make_unique<ShaderRecord>();
            record->hash = hash;
            record->flags = built.flags;
            record->spec_mask = built.spec_mask;
            record->dxil = std::move(built.dxil);
            for (const rl_shader_build::Element& e : built.elements) {
                record->elements.push_back(FileElement{e.usage, e.usage_index, e.instruction, e.swizzle, e.divisor});
            }
            if (spirv && smol) {
                record->spirv.assign(encoded.begin(), encoded.end());
            } else if (spirv) {
                record->spirv = std::move(built.spirv);
                record->flags |= kFlagPlainSpirv;
            }
            // The other form, if an older record has it.
            if (const auto old = g_latest.find(hash); old != g_latest.end()) {
                if (spirv) {
                    record->dxil = old->second->dxil;
                } else {
                    record->spirv = old->second->spirv;
                    record->flags |= old->second->flags & kFlagPlainSpirv;
                }
            }
            AddRecordLocked(std::move(record));
            g_shaders_dirty = true;
            ++g_built_count;
        } else {
            g_build_failed.insert(hash);
            REXLOG_WARN("rl_plume: shader {:016x} could not be built: {}", hash, error);
        }
        g_building.erase(hash);
        g_shaders_cv.notify_all();
        if (g_build_queue.empty() && g_building.empty() && g_shaders_dirty) {
            // All done for now: keep them for the next start.
            g_shaders_dirty = false;
            std::vector<const ShaderRecord*> records;
            for (const auto& [h, r] : g_latest) records.push_back(r);
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_build_began).count();
            REXLOG_WARN("rl_plume: {} shaders built in {:.1f} s ({} could not be)", g_built_count, seconds,
                        g_build_failed.size());
            lock.unlock();
            SaveShaderFile(std::move(records));
            lock.lock();
        }
    }
}

// Once the renderer knows which form of shader it needs.
void StartShaderBuilders() {
    std::lock_guard<std::mutex> lock(g_shaders_mutex);
    LoadShaderFileLocked();
    if (g_builders_started) return;
    g_builders_started = true;
    bool compiler = rl_shader_build::Available();
    const char* wrong = "the shader compiler is missing";
    const char* needed = "dxcompiler.dll must be in the same folder as rally.exe.";
#ifdef _WIN32
    // On D3D12 a compiler is not enough: the shaders have to be signed.
    if (compiler && g_shader_format == plume::RenderShaderFormat::DXIL) {
        const rl_shader_build::Signing signing = rl_shader_build::SignsDxil();
        const char* const how = !signing.works         ? "does not sign shaders"
                                : !signing.dxil_loaded ? "signs shaders by itself"
                                : signing.by_itself    ? "signs shaders by itself (a dxil.dll is loaded, not needed)"
                                                       : "signs shaders with dxil.dll";
        REXLOG_WARN("rl_plume: dxcompiler.dll {} {}{}", signing.version.empty() ? "(no version)" : signing.version, how,
                    signing.works ? "" : ": " + signing.error);
        if (!signing.works) {
            compiler = false;
            if (!signing.by_itself && !signing.dxil_loaded) {
                needed = "This compiler also needs dxil.dll in the same folder as rally.exe.";
            } else {
                wrong = "the shader compiler does not work";
                needed = "It is the file dxcompiler.dll in the folder of rally.exe.";
            }
        }
    }
#endif
    // RL_TEST_NO_COMPILER=1: as if the compiler were not there, a test of the message below.
    if (const char* test = std::getenv("RL_TEST_NO_COMPILER"); test != nullptr && test[0] == '1') compiler = false;
    if (!compiler) {
        const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
        size_t usable = 0;
        for (const auto& [hash, record] : g_latest) usable += HasFormFor(*record, spirv) ? 1 : 0;
        REXLOG_WARN("rl_plume: {}: a shader that rally_shaders.bin does not have cannot be made here ({} in the file "
                    "are usable)", wrong, usable);
        // Nothing to draw with at all: the window would stay black.
        if (usable == 0) {
            EndWithMessage(fmt::format(
                "SEGA Rally Online Arcade cannot draw the game: {}.\n\n"
                "{} It comes with the game's download; unzip that again over this folder "
                "and start the game again.\n\n"
                "The game uses the compiler on its first start to prepare its shaders, and keeps the result "
                "in its cache folder, so a later start does not need it.",
                wrong, needed));
        }
        return;
    }
    g_compiler_usable = true;
    for (const auto& [hash, bytes] : g_containers) QueueIfNeededLocked(hash);
    const uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 3u, 14u) - 2u;
    for (uint32_t i = 0; i < threads; ++i) g_builders.emplace_back(BuilderThread);
    if (!g_build_queue.empty()) {
        REXLOG_WARN("rl_plume: building {} shaders that rally_shaders.bin does not have, on {} threads",
                    g_build_queue.size(), threads);
    }
}

void StopShaderBuilders() {
    std::vector<const ShaderRecord*> records;
    {
        std::lock_guard<std::mutex> lock(g_shaders_mutex);
        g_builders_stop = true;
        g_shaders_cv.notify_all();
    }
    for (std::thread& t : g_builders) {
        if (t.joinable()) t.join();
    }
    g_builders.clear();
    {
        std::lock_guard<std::mutex> lock(g_shaders_mutex);
        if (g_shaders_dirty) {
            g_shaders_dirty = false;
            for (const auto& [h, r] : g_latest) records.push_back(r);
        }
    }
    if (!records.empty()) SaveShaderFile(std::move(records));
}

// The record of a shader the game is drawing with, in the form this renderer
// needs; null when there is none and none can be made. Waits for one that is
// being built: the first frames of a first run stop here until theirs are done.
const ShaderRecord* FindShaderRecord(uint64_t hash) {
    const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
    auto it = g_entry_by_hash.find(hash);
    if (it != g_entry_by_hash.end() && HasFormFor(*it->second, spirv)) return it->second;
    std::unique_lock<std::mutex> lock(g_shaders_mutex);
    QueueIfNeededLocked(hash);
    if (g_build_queued.count(hash) != 0 || g_building.count(hash) != 0) {
        g_wanted_now = hash;
        g_shaders_cv.notify_all();
        g_shaders_cv.wait(lock, [hash] { return g_build_queued.count(hash) == 0 && g_building.count(hash) == 0; });
        g_wanted_now = 0;
    }
    for (const ShaderRecord* r : g_arrived) g_entry_by_hash[r->hash] = r;
    g_arrived.clear();
    it = g_entry_by_hash.find(hash);
    return it != g_entry_by_hash.end() && HasFormFor(*it->second, spirv) ? it->second : nullptr;
}

// What a sampler's fetch constant came to the last time a draw used it (see the
// draw's texture loop).
struct FetchMemo {
    uint8_t raw[24] = {};
    uint64_t frame = UINT64_MAX, epoch = 0;
    uint32_t row = 0, slot = 0, sampler = 0;
};
FetchMemo g_fetch_memo[16];
uint64_t g_fetch_epoch = 0;   // moves on at every resolve

struct HostShader {
    std::unique_ptr<plume::RenderShader> shader;
    std::vector<uint8_t> spirv;   // plume's Vulkan backend keeps the pointer
};
// (container hash, spec constants compiled in) -> shader. For SPIR-V the second
// is always 0: Vulkan takes the spec constants when the pipeline is made.
std::map<std::pair<uint64_t, uint32_t>, HostShader> g_host_shaders;

plume::RenderShader* GetShader(const ShaderRecord& e, uint32_t spec) {
    const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
    const uint32_t key_spec = spirv ? 0u : (spec & e.spec_mask);
    const auto key = std::make_pair(e.hash, key_spec);
    auto it = g_host_shaders.find(key);
    if (it != g_host_shaders.end()) return it->second.shader.get();

    HostShader made;
    const uint8_t* data = nullptr;
    uint64_t size = 0;
    if (spirv && (e.flags & kFlagPlainSpirv) != 0) {
        made.spirv = e.spirv;
        data = made.spirv.data();
        size = made.spirv.size();
    } else if (spirv) {
        const size_t decoded = smolv::GetDecodedBufferSize(e.spirv.data(), e.spirv.size());
        made.spirv.resize(decoded);
        if (decoded != 0 && smolv::Decode(e.spirv.data(), e.spirv.size(), made.spirv.data(), decoded)) {
            data = made.spirv.data();
            size = decoded;
        }
    } else {
        for (const auto& [value, blob] : e.dxil) {
            if (value == key_spec) {
                data = blob.data();
                size = blob.size();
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

// How one input of the vertex shader is fed from an element of the declaration.
//
// Component order: the translated shader applies the order its own fetch
// instruction was compiled with, and the console's library adds the
// declaration type's on top when it binds the two. So the type's order is the
// host's job. Where the bytes can go to the GPU as they are (swapped to host
// order) it is done by the choice of format; otherwise the element is turned
// into four floats here, in that order.
//
// XenosRecomp declares normals, tangents and binormals as four unsigned
// integers: the bits of floats, or one packed word that the shader unpacks when
// its "packed normal" switch is on. Blend indices are four unsigned integers.
enum FeedKind : uint32_t {
    kFeedCopy,         // the guest's bytes in host order
    kFeedFloats,       // four floats made here
    kFeedFloatBits,    // four floats made here, declared as integers (see above)
};
struct VertexFeed {
    plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
    FeedKind kind = kFeedCopy;
    uint32_t src_bytes = 0, dst_bytes = 0;
    uint32_t float_components = 0;   // floats at the start of the host element, for a rectangle's fourth corner
    bool packed_normal = false;
};

uint32_t SwizzleOrder(uint32_t x, uint32_t y, uint32_t z, uint32_t w) { return x | (y << 3) | (z << 6) | (w << 9); }

bool DescribeFeed(uint32_t type, uint8_t usage, VertexFeed& out) {
    using F = plume::RenderFormat;
    const uint32_t format = type & 0x3F;
    const bool is_signed = ((type >> 8) & 1) != 0;
    const bool integer = ((type >> 9) & 1) != 0;
    const uint32_t swizzle = (type >> 10) & 0xFFF;
    const bool bits = usage == 3 || usage == 6 || usage == 7;   // normal, tangent, binormal
    out = VertexFeed();
    out.src_bytes = VertexFormatBytes(format);
    if (out.src_bytes == 0) return false;
    out.dst_bytes = out.src_bytes;

    if (usage == 2) {   // blend indices: integers as they are
        if (format != 6 || !integer || swizzle != SwizzleOrder(0, 1, 2, 3)) return false;
        out.format = is_signed ? F::R8G8B8A8_SINT : F::R8G8B8A8_UINT;
        return true;
    }
    if (bits && format == 16 && !integer && is_signed && swizzle == SwizzleOrder(0, 1, 2, 5)) {
        out.format = F::R32_UINT;   // 10_11_11, unpacked by the shader
        out.packed_normal = true;
        return true;
    }
    // The forms that go to the GPU as they are.
    switch (format) {
        case 36: if (swizzle == SwizzleOrder(0, 4, 4, 5)) { out.format = bits ? F::R32_UINT : F::R32_FLOAT; out.float_components = bits ? 0 : 1; return true; } break;
        case 37: if (swizzle == SwizzleOrder(0, 1, 4, 5)) { out.format = bits ? F::R32G32_UINT : F::R32G32_FLOAT; out.float_components = bits ? 0 : 2; return true; } break;
        case 57: if (swizzle == SwizzleOrder(0, 1, 2, 5)) { out.format = bits ? F::R32G32B32_UINT : F::R32G32B32_FLOAT; out.float_components = bits ? 0 : 3; return true; } break;
        case 38: if (swizzle == SwizzleOrder(0, 1, 2, 3)) { out.format = bits ? F::R32G32B32A32_UINT : F::R32G32B32A32_FLOAT; out.float_components = bits ? 0 : 4; return true; } break;
        case 31: if (!bits && swizzle == SwizzleOrder(0, 1, 4, 5)) { out.format = F::R16G16_FLOAT; return true; } break;
        case 32: if (!bits && swizzle == SwizzleOrder(0, 1, 2, 3)) { out.format = F::R16G16B16A16_FLOAT; return true; } break;
        case 6:
            if (bits || integer) break;
            // D3DCOLOR: the swapped dword read as B8G8R8A8 is the order its type asks for.
            if (!is_signed && swizzle == SwizzleOrder(2, 1, 0, 3)) { out.format = F::B8G8R8A8_UNORM; return true; }
            if (swizzle == SwizzleOrder(0, 1, 2, 3)) { out.format = is_signed ? F::R8G8B8A8_SNORM : F::R8G8B8A8_UNORM; return true; }
            break;
        case 25:
            if (bits || integer || swizzle != SwizzleOrder(0, 1, 4, 5)) break;
            out.format = is_signed ? F::R16G16_SNORM : F::R16G16_UNORM;
            return true;
        case 26:
            if (bits || integer || swizzle != SwizzleOrder(0, 1, 2, 3)) break;
            out.format = is_signed ? F::R16G16B16A16_SNORM : F::R16G16B16A16_UNORM;
            return true;
        default: break;
    }
    // Everything else becomes four floats.
    switch (format) {
        case 6: case 7: case 16: case 17: case 25: case 26: case 31: case 32: case 36: case 37: case 38: case 57: break;
        default: return false;
    }
    out.kind = bits ? kFeedFloatBits : kFeedFloats;
    out.format = bits ? F::R32G32B32A32_UINT : F::R32G32B32A32_FLOAT;
    out.dst_bytes = 16;
    out.float_components = bits ? 0 : 4;
    return true;
}

float HalfToFloat(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
    float value;
    if (exponent == 0) {
        value = std::ldexp(float(mantissa), -24);
    } else if (exponent == 31) {
        value = mantissa == 0 ? INFINITY : NAN;
    } else {
        value = std::ldexp(float(mantissa | 0x400), int(exponent) - 25);
    }
    return sign ? -value : value;
}

// A field of `bits` bits read as the type says: a whole number, or a fraction
// of the largest value it can hold.
float FieldToFloat(uint32_t raw, uint32_t bits, bool is_signed, bool integer) {
    if (is_signed) {
        const int32_t v = int32_t(raw << (32 - bits)) >> (32 - bits);
        if (integer) return float(v);
        return std::max(float(v) / float((1u << (bits - 1)) - 1), -1.0f);
    }
    return integer ? float(raw) : float(raw) / float(bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1);
}

// The four floats of an element: its components as the format gives them, in
// the order the type asks for. `p` is the element in host byte order.
void ElementToFloats(const uint8_t* p, uint32_t type, float out[4]) {
    const uint32_t format = type & 0x3F;
    const bool is_signed = ((type >> 8) & 1) != 0;
    const bool integer = ((type >> 9) & 1) != 0;
    float c[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    uint32_t word = 0;
    uint16_t half[4] = {};
    switch (format) {
        case 36: std::memcpy(c, p, 4); break;
        case 37: std::memcpy(c, p, 8); break;
        case 57: std::memcpy(c, p, 12); break;
        case 38: std::memcpy(c, p, 16); break;
        case 31: case 32:
            std::memcpy(half, p, format == 31 ? 4 : 8);
            for (uint32_t i = 0; i < (format == 31 ? 2u : 4u); ++i) c[i] = HalfToFloat(half[i]);
            break;
        case 6:
            for (uint32_t i = 0; i < 4; ++i) c[i] = FieldToFloat(p[i], 8, is_signed, integer);
            break;
        case 25: case 26:
            std::memcpy(half, p, format == 25 ? 4 : 8);
            for (uint32_t i = 0; i < (format == 25 ? 2u : 4u); ++i) c[i] = FieldToFloat(half[i], 16, is_signed, integer);
            break;
        case 7:    // 2_10_10_10: x in the low ten bits
            std::memcpy(&word, p, 4);
            c[0] = FieldToFloat(word & 0x3FF, 10, is_signed, integer);
            c[1] = FieldToFloat((word >> 10) & 0x3FF, 10, is_signed, integer);
            c[2] = FieldToFloat((word >> 20) & 0x3FF, 10, is_signed, integer);
            c[3] = FieldToFloat(word >> 30, 2, is_signed, integer);
            break;
        case 16:   // 10_11_11: x in the low eleven bits
            std::memcpy(&word, p, 4);
            c[0] = FieldToFloat(word & 0x7FF, 11, is_signed, integer);
            c[1] = FieldToFloat((word >> 11) & 0x7FF, 11, is_signed, integer);
            c[2] = FieldToFloat(word >> 22, 10, is_signed, integer);
            break;
        case 17:   // 11_11_10: x in the low ten bits
            std::memcpy(&word, p, 4);
            c[0] = FieldToFloat(word & 0x3FF, 10, is_signed, integer);
            c[1] = FieldToFloat((word >> 10) & 0x7FF, 11, is_signed, integer);
            c[2] = FieldToFloat(word >> 21, 11, is_signed, integer);
            break;
        default: break;
    }
    const uint32_t swizzle = (type >> 10) & 0xFFF;
    for (uint32_t lane = 0; lane < 4; ++lane) {
        const uint32_t sel = (swizzle >> (3 * lane)) & 0x7;
        out[lane] = sel < 4 ? c[sel] : sel == 4 ? 0.0f : sel == 5 ? 1.0f : c[lane];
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
    // For the alpha channel a colour factor is the same thing as its alpha
    // factor, and D3D12 takes only the alpha ones there (it refuses the
    // pipeline otherwise; the game does ask for "destination colour").
    auto alpha_factor = [](plume::RenderBlend f) {
        using B = plume::RenderBlend;
        switch (f) {
            case B::SRC_COLOR: return B::SRC_ALPHA;
            case B::INV_SRC_COLOR: return B::INV_SRC_ALPHA;
            case B::DEST_COLOR: return B::DEST_ALPHA;
            case B::INV_DEST_COLOR: return B::INV_DEST_ALPHA;
            default: return f;
        }
    };
    d.srcBlendAlpha = alpha_factor(ToRenderBlend(asrc));
    d.blendOpAlpha = ToRenderBlendOp(aop);
    d.dstBlendAlpha = alpha_factor(ToRenderBlend(adst));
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

plume::RenderStencilOp ToStencilOp(uint32_t op) {
    using O = plume::RenderStencilOp;
    switch (op & 7u) {
        case 1: return O::ZERO;
        case 2: return O::REPLACE;
        case 3: return O::INCREMENT_AND_CLAMP;
        case 4: return O::DECREMENT_AND_CLAMP;
        case 5: return O::INVERT;
        case 6: return O::INCREMENT_AND_WRAP;
        case 7: return O::DECREMENT_AND_WRAP;
        default: return O::KEEP;
    }
}

// RB_DEPTHCONTROL: stencil enable in bit 0, z enable in bit 1, z write in bit
// 2, the depth comparison in bits 4-6, two-sided stencil in bit 7, then the
// stencil comparison and its fail, pass and depth-fail operations in three
// bits each from bit 8 (front faces) and from bit 20 (back faces).
// RB_STENCILREFMASK: reference, read mask and write mask, a byte each.
void ApplyDepthControl(plume::RenderGraphicsPipelineDesc& desc, uint32_t depth_control, uint32_t stencil_ref_mask) {
    const bool z_enable = ((depth_control >> 1) & 1) != 0;
    const bool z_write = z_enable && ((depth_control >> 2) & 1) != 0;
    const uint32_t zfunc = z_enable ? ((depth_control >> 4) & 7) : 7u;
    desc.depthFunction = ToComparisonFunc(zfunc);
    desc.depthWriteEnabled = z_write;
    desc.depthEnabled = (zfunc != 7u) || z_write;
    if ((depth_control & 1u) == 0) return;
    desc.stencilEnabled = true;
    desc.stencilReference = stencil_ref_mask & 0xFF;
    desc.stencilReadMask = (stencil_ref_mask >> 8) & 0xFF;
    desc.stencilWriteMask = (stencil_ref_mask >> 16) & 0xFF;
    desc.stencilFrontFace.compareFunction = ToComparisonFunc(depth_control >> 8);
    desc.stencilFrontFace.failOp = ToStencilOp(depth_control >> 11);
    desc.stencilFrontFace.passOp = ToStencilOp(depth_control >> 14);
    desc.stencilFrontFace.depthFailOp = ToStencilOp(depth_control >> 17);
    if ((depth_control & 0x80u) != 0) {
        desc.stencilBackFace.compareFunction = ToComparisonFunc(depth_control >> 20);
        desc.stencilBackFace.failOp = ToStencilOp(depth_control >> 23);
        desc.stencilBackFace.passOp = ToStencilOp(depth_control >> 26);
        desc.stencilBackFace.depthFailOp = ToStencilOp(depth_control >> 29);
    } else {
        desc.stencilBackFace = desc.stencilFrontFace;
    }
}

// The stencil values a draw with this state can leave behind, added to `values`.
void NoteStencilWrites(std::vector<uint8_t>& values, uint32_t depth_control, uint32_t stencil_ref_mask) {
    if ((depth_control & 1u) == 0 || ((stencil_ref_mask >> 16) & 0xFF) == 0) return;
    auto add = [&](uint8_t v) {
        if (std::find(values.begin(), values.end(), v) == values.end() && values.size() < 16) values.push_back(v);
    };
    const uint32_t faces = (depth_control & 0x80u) != 0 ? 2u : 1u;
    for (uint32_t face = 0; face < faces; ++face) {
        const uint32_t ops = depth_control >> (face == 0 ? 11 : 23);
        for (uint32_t k = 0; k < 3; ++k) {
            const uint32_t op = (ops >> (3 * k)) & 7u;
            if (op == 2) {
                add(uint8_t(stencil_ref_mask & 0xFF));
            } else if (op == 1) {
                add(0);
            } else if (op != 0) {
                SayOnce(fmt::format("stencil operation {} (the 8888 view of depth will miss its values)", op));
            }
        }
    }
}

// ---------------------------------------------------------------- bring-up

// The window's client size once it has stood still for a few frames (a window
// being dragged would otherwise remake every picture at every frame); false
// when there is none yet.
bool SettledWindow(uint32_t& width, uint32_t& height) {
    uint32_t w = 0, h = 0;
    if (g_swapchain != nullptr) {
        w = g_swapchain->getWidth();
        h = g_swapchain->getHeight();
    }
#ifdef _WIN32
    RECT client{};
    if ((w == 0 || h == 0) && g_window != nullptr && GetClientRect(g_window, &client)) {
        w = uint32_t(client.right);
        h = uint32_t(client.bottom);
    }
#endif
    static uint32_t seen_w = 0, seen_h = 0, used_w = 0, used_h = 0, still = 0;
    if (w != 0 && h != 0) {   // minimised: keep the last real size
        if (w != seen_w || h != seen_h) {
            seen_w = w;
            seen_h = h;
            still = 0;
        } else if (still < 4) {
            ++still;
        }
        if (used_w == 0 || still == 4) {
            used_w = w;
            used_h = h;
        }
    }
    width = used_w;
    height = used_h;
    return used_w != 0;
}

// The host width of a picture the game makes 1280 wide, at `scale` and the
// shape `aspect`: 1280 * scale at 16:9 exactly, else 720 * scale * aspect to a
// multiple of 8, so that the pictures of half, a quarter and an eighth of the
// screen (the blur chain's) are whole numbers of host pixels too. The camera
// has the shape exactly; the picture is within 4 pixels of it, and the present
// shows it at the exact shape.
uint32_t WideWidth(uint32_t scale, float aspect) {
    if (std::fabs(aspect - 16.0f / 9.0f) < 0.001f) return 1280 * scale;
    const double w = 720.0 * double(scale) * double(aspect);
    return std::max<uint32_t>(8, uint32_t(std::lround(w / 8.0)) * 8);
}

// The size to draw a picture of the game's 1280x720 at, for the shape `aspect`:
// RL_PLUME_SCALE, else the setting. "The window's" is the largest picture of
// that shape that fits the window, pixel for pixel, as in daytona_recomp; what
// is drawn is then copied into the window and not scaled.
//
// Neither is larger than the graphics card's largest picture (16384 on most): a
// multiple steps down to one that is not, the window's size keeps its shape and
// shrinks, as in daytona_recomp. RL_TEST_MAX_TEXTURE=<pixels>: a card with that limit.
struct FrameSize {
    uint32_t w = 1280, h = 720;
    bool window = false;
};
uint32_t LargestPicture() {
    static const char* const test = std::getenv("RL_TEST_MAX_TEXTURE");
    if (test != nullptr) return uint32_t(std::max(std::atoi(test), 1280));
    const uint64_t most = g_device != nullptr ? g_device->getCapabilities().maxTextureSize : 0;
    return most != 0 ? uint32_t(std::min<uint64_t>(most, UINT32_MAX)) : UINT32_MAX;   // 0: it does not say
}
FrameSize WantedFrame(float aspect) {
    static const int forced = [] {
        const char* p = std::getenv("RL_PLUME_SCALE");
        return p != nullptr ? std::atoi(p) : -1;
    }();
    const int wanted = forced >= 0 ? forced : g_scale_request.load();
    const uint32_t most = LargestPicture();
    uint32_t sw = 0, sh = 0;
    if (wanted <= 0 && SettledWindow(sw, sh)) {
        const double shape = double(aspect);
        const uint32_t h = uint32_t(std::clamp<long>(std::lround(std::min(double(sh), double(sw) / shape)), 180, 4320));
        uint32_t w = uint32_t(std::lround(double(h) * shape));
        // A window of the picture's own shape gets its own width, not a rounding of it.
        if (w + 2 >= sw && w <= sw + 2 && h <= sh) w = sw;
        w = std::clamp<uint32_t>(w, 16, 15360);
        const uint32_t longest = std::max(w, h);
        if (longest <= most) return {w, h, true};
        return {uint32_t(uint64_t(w) * most / longest), uint32_t(uint64_t(h) * most / longest), true};
    }
    const uint32_t asked = uint32_t(std::clamp(wanted, 1, 6));
    uint32_t scale = asked;
    while (scale > 1 && std::max(WideWidth(scale, aspect), 720 * scale) > most) --scale;
    static uint32_t said = 0;   // the scale it was last said about
    if (scale != asked && said != asked) {
        REXLOG_WARN("rl_plume: internal resolution {} was asked for; this graphics card makes pictures of {} pixels "
                    "at most, so it is {}", asked, most, scale);
    }
    said = scale != asked ? asked : 0;
    return {WideWidth(scale, aspect), 720 * scale, false};
}
void TakeFrameSize(const FrameSize& size, float aspect) {
    g_aspect = aspect;
    g_wide_w = size.w;
    g_wide_h = size.h;
    g_window_sized = size.window;
    REXLOG_WARN("rl_plume: internal resolution {}: a picture of {}x{}, shape {:.4f}:1",
                size.window ? std::string("the window's") : fmt::format("{} times the game's", size.h / 720), g_wide_w,
                g_wide_h, g_aspect);
}

bool InitLocked() {
    if (g_init_attempted) return g_init_ok;
    g_init_attempted = true;

    TakeFrameSize(WantedFrame(rl_aspect::Wanted()), rl_aspect::Wanted());
    TakeAntialiasing(AskedSamples());

    // RL_TEST_NO_DEVICE=1: as if neither D3D12 nor Vulkan were there, a test of
    // the message below on a PC that has both.
    const char* no_device_test = std::getenv("RL_TEST_NO_DEVICE");
    const bool no_device = no_device_test != nullptr && no_device_test[0] == '1';
#ifdef _WIN32
    // RL_PLUME_BACKEND=vulkan: a test switch, to run the path a Steam Deck uses
    // on a Windows PC.
    const char* backend_opt = std::getenv("RL_PLUME_BACKEND");
    if (!no_device && (backend_opt == nullptr || std::string_view(backend_opt) != "vulkan")) {
        g_interface = plume::CreateD3D12Interface();
        g_backend = "D3D12";
        if (g_interface != nullptr) {
            g_device = g_interface->createDevice();
            if (g_device == nullptr) {
                // A D3D12 that offers no device (an old card, a driver that is
                // too old): Vulkan may still work.
                REXLOG_WARN("rl_plume: D3D12 interface created but createDevice() failed; trying Vulkan");
                g_interface.reset();
            }
        }
    }
#endif
    if (g_interface == nullptr && !no_device) {
        g_interface = plume::CreateVulkanInterface();
        g_backend = "Vulkan";
        if (g_interface != nullptr) {
            g_device = g_interface->createDevice();
            if (g_device == nullptr) {
                REXLOG_WARN("rl_plume: Vulkan interface created but createDevice() failed");
                g_interface.reset();
            }
        }
    }
    if (g_interface == nullptr || g_device == nullptr) {
        // Nothing can be drawn this run: say so instead of a black window.
        EndWithMessage(
            "SEGA Rally Online Arcade could not start its graphics: this PC offered neither "
            "Direct3D 12 nor Vulkan.\n\n"
            "Install the latest driver for your graphics card from its maker (AMD, Intel or "
            "NVIDIA) and start the game again. A very old graphics card may not be able to run "
            "the game.\n\n"
            "The newest file in the logs folder has the details.");
    }
    g_shader_format = g_interface->getCapabilities().shaderFormat;
    const auto& desc = g_device->getDescription();
    REXLOG_WARN("rl_plume: {} device ready: \"{}\", shader format {}", g_backend, desc.name,
                static_cast<uint32_t>(g_shader_format));
    // Again, now that the card can be asked for its largest picture.
    if (const FrameSize now = WantedFrame(g_aspect); now.w != g_wide_w || now.h != g_wide_h) TakeFrameSize(now, g_aspect);
    if (g_shader_format != plume::RenderShaderFormat::DXIL && g_shader_format != plume::RenderShaderFormat::SPIRV) {
        REXLOG_WARN("rl_plume: the shader file holds DXIL and SPIR-V only");
        return false;
    }

    g_queue = g_device->createCommandQueue(plume::RenderCommandListType::DIRECT);
    // Command lists come from the queue they will run on, not the device.
    for (uint32_t i = 0; i < 2; ++i) {
        g_cmds[i] = g_queue != nullptr ? g_queue->createCommandList() : nullptr;
        g_fences[i] = g_device->createCommandFence();
    }
    g_cmd = g_cmds[g_slot].get();
    g_upload_cmd = g_queue != nullptr ? g_queue->createCommandList() : nullptr;
    for (auto& list : g_upload_cmds) list = g_queue != nullptr ? g_queue->createCommandList() : nullptr;
    g_upload_fence = g_device->createCommandFence();
    if (g_queue == nullptr || g_cmds[0] == nullptr || g_cmds[1] == nullptr || g_upload_cmd == nullptr ||
        g_upload_cmds[0] == nullptr || g_upload_cmds[1] == nullptr ||
        g_fences[0] == nullptr || g_fences[1] == nullptr ||
        g_upload_fence == nullptr) {
        REXLOG_WARN("rl_plume: frame set-up failed");
        return false;
    }
    StartShaderBuilders();
    g_init_ok = true;
    return true;
}

void RebuildBackbufferTargets() {
    g_backbuffer_fbs.clear();
    if (g_swapchain == nullptr) return;
    g_window_w_shown.store(g_swapchain->getWidth());
    g_window_h_shown.store(g_swapchain->getHeight());
    const uint32_t n = g_swapchain->getTextureCount();
    g_backbuffer_fbs.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        const plume::RenderTexture* tex = g_swapchain->getTexture(i);
        plume::RenderFramebufferDesc fb(&tex, 1, nullptr);
        g_backbuffer_fbs.push_back(g_device->createFramebuffer(fb));
    }
}

// Nothing may still be running against the swap chain's images before they go.
void WaitForFramesInFlight() {
    for (uint32_t i = 0; i < 2; ++i) {
        if (g_fence_pending[i]) {
            g_queue->waitForCommandFence(g_fences[i].get());
            g_fence_pending[i] = false;
        }
    }
}

// The swap chain is to be made again, on a new surface, between two pictures.
void LetSwapchainGo(const char* reason) {
    REXLOG_WARN("rl_plume: {}: a new swap chain", reason);
    g_swapchain_reason = reason;
    WaitForFramesInFlight();
    g_backbuffer_fbs.clear();
    g_swapchain.reset();
}

// V-Sync changed in the settings: taken up here, between two pictures (nothing
// is acquired). On D3D12 it is a flag of each present, so nothing is made again.
// On Vulkan the present mode and the number of images belong to the swap chain:
// it is let go, and EnsureSwapchain makes a new one (a window takes one at a
// time), now or at the next frame. (daytona_recomp's FollowVsyncSetting.)
void FollowVsyncSetting() {
    const bool tear_free = TearFreePresent();
    if (g_swapchain == nullptr || tear_free == g_swapchain_tear_free) return;
    if (std::string_view(g_backend) == "D3D12") {
        g_swapchain->setVsyncEnabled(tear_free);
        g_swapchain_tear_free = tear_free;
        REXLOG_WARN("rl_plume: V-Sync changed: {}", tear_free ? "no tearing" : "tearing allowed");
        return;
    }
    LetSwapchainGo("V-Sync changed");
}

// The window is on another screen (WindowIsOn). Plume asks a surface for its
// present modes once, when it is made, so the choice made for the first screen
// (EnsureSwapchain) would stay, and with it what the settings say about it. On
// D3D12 every screen has the same. V-Sync on chooses by the screen too: mailbox, or
// what there is without it. (daytona_recomp's FollowScreen.)
void FollowScreen() {
    if (!g_screen_changed.load(std::memory_order_relaxed)) return;
    g_screen_changed.store(false, std::memory_order_relaxed);
    if (g_swapchain == nullptr || std::string_view(g_backend) == "D3D12") return;
    LetSwapchainGo("the window is on another screen");
}

bool EnsureSwapchain() {
    FollowVsyncSetting();
    FollowScreen();
    if (g_swapchain != nullptr) {
        if (!g_swapchain->needsResize()) return true;
        WaitForFramesInFlight();
        g_backbuffer_fbs.clear();
        TestRefuseResize(*g_swapchain, std::string_view(g_backend) == "D3D12");
        if (g_swapchain->resize() || g_swapchain->getWidth() == 0 || g_swapchain->getHeight() == 0) {
            RebuildBackbufferTargets();
            REXLOG_WARN("rl_plume: swap chain resized to {}x{}", g_swapchain->getWidth(), g_swapchain->getHeight());
            return !g_swapchain->needsResize();
        }
        // The window has a size and yet it failed: on Vulkan this surface may not offer
        // the present mode any more, on D3D12 the old pictures are gone by now.
        LetSwapchainGo("the resize failed");
    }
#if defined(_WIN32) || defined(__linux__)
    if (!HaveWindow()) return false;
    // Without tearing and without waiting for the display, as daytona_recomp
    // does it. D3D12: "present wait" makes a present with vsync on use sync
    // interval 0 without the tearing flag; with vsync off it changes nothing, and
    // it is fixed for the life of the swap chain, so it is always on, for a vsync
    // switched on later. Vulkan: the mailbox mode, which
    // wants three images (one shown, one waiting, one to draw into). Frame
    // latency 2 (at least 1: the swap chain is made with the waitable-object
    // flag).
    const bool tear_free = TearFreePresent();
    const bool d3d12 = std::string_view(g_backend) == "D3D12";
    plume::RenderSwapChainDesc sc(g_window, kColorFormat, (tear_free && !d3d12) ? 3 : 2, d3d12, 2);
    // RL_TEST_NO_IMMEDIATE (Vulkan)=1: as if there were no immediate mode; =2: nor a
    // mailbox one (V-Sync off). RL_TEST_NO_MAILBOX=1, with V-Sync on: as if this
    // screen had no mailbox mode; =2: as if RL_TEST_OTHER_SCREEN's had none.
    const auto number = [](const char* v) { return v == nullptr ? 0 : std::atoi(v); };
    static const int test_modes = number(std::getenv("RL_TEST_NO_IMMEDIATE"));
    static const int test_mailbox = number(std::getenv("RL_TEST_NO_MAILBOX"));
    const int test = g_test_screen_moved ? 0 : test_modes;
    const bool hide_mailbox = test_mailbox == (g_test_screen_moved ? 2 : 1);
    sc.preferMailbox = tear_free && !d3d12 && !hide_mailbox;
    TestRefuseSurfaces(g_swapchain_reason, d3d12);
    bool no_surface = false;
    const auto create = [&] {
        auto made = g_queue->createSwapChain(sc);
        no_surface = made != nullptr && !d3d12 && !HasSurface(*made);
        if (no_surface) made.reset();   // nothing may be asked of that one
        return made;
    };
    auto chain = create();
    if (chain != nullptr) chain->setVsyncEnabled(tear_free);
    // A Vulkan swap chain is born empty; its images appear on the first resize. A D3D12
    // one is empty only when it could not be created, and then stays so.
    if (chain != nullptr && chain->isEmpty()) chain->resize();
    // Vulkan with no mailbox mode on this surface: plume fell back to the mode
    // that waits for the display, which would pace the game; tearing instead.
    if (chain != nullptr && !chain->isEmpty() && tear_free && !d3d12 && test == 0 &&
        std::string_view(chain->getPresentModeName()) == "fifo") {
        chain->setVsyncEnabled(false);
        chain->resize();
    }
    // Vulkan, V-Sync off, and the surface has no immediate mode: plume made a FIFO
    // swap chain, which waits, and so would "off" be slower than "on". The nearest it
    // can have is mailbox: it does not tear, but does not wait either. Asked for by
    // the rule plume has for V-Sync on, on a new swap chain because of the third
    // image. Where that did not give mailbox either it is FIFO, and with two images
    // again: a third one is a picture more that waits its turn. (daytona_recomp does
    // the same.)
    VsyncGives gives = VsyncGives::kWhatItSays;
    if (chain != nullptr && !chain->isEmpty() && !tear_free && !d3d12 &&
        (test > 0 || std::string_view(chain->getPresentModeName()) != "immediate")) {
        const auto again = [&](bool mailbox) {
            chain.reset();   // a window takes only one surface at a time
            sc.textureCount = mailbox ? 3 : 2;
            sc.preferMailbox = mailbox;
            chain = create();
            if (chain == nullptr) return false;
            chain->setVsyncEnabled(true);
            if (chain->isEmpty()) chain->resize();
            return !chain->isEmpty() && std::string_view(chain->getPresentModeName()) == "mailbox";
        };
        gives = VsyncGives::kOffWaiting;
        if (test < 2 && again(true)) {
            gives = VsyncGives::kOffNoTearing;
        } else {
            again(false);
        }
    }
    if (chain == nullptr || chain->isEmpty()) {
        // Which it is: the window gives no surface (or the driver no swap chain on
        // it), or it has no size yet. Both are tried again at the next picture.
        if (chain == nullptr || (chain->getWidth() != 0 && chain->getHeight() != 0)) {
            // One line for each try; after ten in a row only for every 300th.
            if (++g_swapchain_refused <= 10 || g_swapchain_refused % 300 == 0) {
                REXLOG_WARN("rl_plume: no picture for now ({}) -- {}; try {}, the next one comes with the next picture",
                            g_swapchain_reason, no_surface ? "the window gave no surface to show it on"
                                                           : "the swap chain could not be created", g_swapchain_refused);
            }
        } else if (!g_swapchain_warned) {
            g_swapchain_warned = true;
            REXLOG_WARN("rl_plume: no swap chain yet (the window has no size); trying again at the next frame");
        }
        return false;
    }
    g_swapchain = std::move(chain);
    g_swapchain_tear_free = tear_free;
    g_swapchain_refused = 0;
    // A Vulkan acquire needs a semaphore to signal, and its present must wait
    // for the submit that wrote the image.
    for (uint32_t i = 0; i < 2; ++i) {
        g_acquire_sems[i] = g_device->createCommandSemaphore();
        g_render_sems[i] = g_device->createCommandSemaphore();
    }
    RebuildBackbufferTargets();
    if (tear_free && !d3d12) {
        const std::string_view mode = g_swapchain->getPresentModeName();
        if (mode == "immediate") gives = VsyncGives::kOnMayTear;
        if (mode == "fifo") gives = VsyncGives::kOnWaiting;
    }
    g_vsync_gives.store(gives, std::memory_order_relaxed);
    const char* how = tear_free ? "no tearing" : "tearing allowed";
    if (gives == VsyncGives::kOffNoTearing) {
        how = "V-Sync off was asked for, but this display offers no present that tears; the one that does not wait instead";
    } else if (gives == VsyncGives::kOffWaiting) {
        how = "V-Sync off was asked for, but this display only offers a present that waits";
    } else if (gives == VsyncGives::kOnMayTear) {
        how = "it may tear: V-Sync is on, but this display offers no present without tearing that does not wait";
    } else if (gives == VsyncGives::kOnWaiting) {
        how = "no tearing; waits for the display when the game is ahead of it";
    }
    REXLOG_WARN("rl_plume: swap chain ready: {}x{}, {} images, {}{}", g_swapchain->getWidth(),
                g_swapchain->getHeight(), g_swapchain->getTextureCount(), how,
                d3d12 ? "" : fmt::format(" (present mode {})", g_swapchain->getPresentModeName()));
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
std::vector<ArenaChunk> g_arena_slots[2];   // one arena for each of the two frames
size_t g_arena_chunk = 0;
uint64_t g_arena_used = 0;

UploadSpan ArenaTake(uint64_t bytes, uint64_t align) {
    std::vector<ArenaChunk>& g_arena_chunks = g_arena_slots[g_slot];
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
        plume::RenderBufferFlags flags = plume::RenderBufferFlag::VERTEX | plume::RenderBufferFlag::INDEX |
                                         plume::RenderBufferFlag::CONSTANT;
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

// ---------------------------------------------------------------- host images

// A texture the renderer draws into or copies into: a render target, or the
// host side of a texture the game resolves into. Its layout is followed here so
// that a barrier is recorded only when it changes.
// The internal resolution: every picture the game draws into (its targets, the
// pictures it resolves them to, the 8888 views of depth) is made larger than
// the game's own size by the same factor (g_wide_h / 720 down), and what is
// drawn into one is placed with its coordinates multiplied the same. Everything
// else keeps the game's sizes: a HostImage's width and height are the game's,
// the shaders' texel sizes are the game's, and the texture coordinates are
// fractions anyway. The factor is a whole number or, for the window's own size,
// any ([Graphics] internal_resolution_scale; WantedFrame).
//
// The picture's shape ([Graphics] aspect_ratio, rl_aspect.cpp) scales X apart
// from Y: a game x becomes HostX(x) = x * g_wide_w / 1280 and a game y becomes
// HostY(y) = y * g_wide_h / 720, rounded to the nearest whole host pixel, and
// so does every width and height. The game still thinks in
// 1280x720 and every picture it draws into is widened alike (the 512x512 and
// shadow passes too: they are sampled by fractions, so a wider one is only
// sharper across), which keeps every pass consistent with the others. One rule
// for picture sizes, rectangles and viewport edges: a resolve copies exact
// boxes between pictures, and box and picture must agree to the pixel. At 16:9
// and a whole number n, HostX(x) is x * n and HostY(y) is y * n exactly.
int32_t HostX(int32_t x) {
    return int32_t(std::floor(double(x) * double(g_wide_w) / 1280.0 + 0.5));
}
int32_t HostY(int32_t y) {
    return int32_t(std::floor(double(y) * double(g_wide_h) / 720.0 + 0.5));
}
uint32_t HostW(uint32_t width) { return uint32_t(std::max(HostX(int32_t(width)), 1)); }
uint32_t HostH(uint32_t height) { return uint32_t(std::max(HostY(int32_t(height)), 1)); }
// A viewport edge: a whole game pixel lands where HostX and HostY put it.
float HostXf(float x) {
    const float whole = std::round(x);
    if (std::fabs(x - whole) < 1e-4f && std::fabs(whole) < 65536.0f) return float(HostX(int32_t(whole)));
    return float(double(x) * double(g_wide_w) / 1280.0);
}
float HostYf(float y) {
    const float whole = std::round(y);
    if (std::fabs(y - whole) < 1e-4f && std::fabs(whole) < 65536.0f) return float(HostY(int32_t(whole)));
    return float(double(y) * double(g_wide_h) / 720.0);
}
plume::RenderViewport HostViewport(const plume::RenderViewport& v) {
    const float x0 = HostXf(v.x), x1 = HostXf(v.x + v.width);
    const float y0 = HostYf(v.y), y1 = HostYf(v.y + v.height);
    return plume::RenderViewport(x0, y0, x1 - x0, y1 - y0, v.minDepth, v.maxDepth);
}
plume::RenderRect HostRect(const plume::RenderRect& r) {
    return plume::RenderRect(HostX(r.left), HostY(r.top), HostX(r.right), HostY(r.bottom));
}

// The wide picture, stage two: the game's 2D (HUD, menus, text, the loading box,
// result tables; the title logo is 3D, rl_aspect.cpp) in the centre 16:9 block of a
// picture of any other shape, so that it keeps the console's proportions. This is the ONE
// place that decides it (Hud2DKindOf, HudQuadInside) and places it
// (Squeeze2DVertices, CentredViewport, CentredRect); Draw calls them.
//
// How the game draws its 2D (frame dumps and draw traces, 2026-12-22): all
// of it but the rev counter's ring (k2DViewport below) is a DrawVerticesUP
// with the vertex shader 4a2932a7..., whatever
// the pixel shader, whose positions are already the screen's -1..1 (the shader
// passes them through), into a 1280-wide target: the picture shown, or a
// 1280x720 layer that is then laid over the picture with the vertex shader
// 96e85b58..., mostly whole (a full-screen quad) but during menu transitions
// piece by piece (a quad over one element, its texture coordinates the
// element's place in the layer). The same 2D shader also draws into the small
// offscreen pictures of a race (768x512, 384x256): those are not the screen,
// and the width rule leaves them alone.
//
// The rule, vertex by vertex (one draw can hold a full-screen strip and a
// small panel together, as the loading box does): a position on a side edge
// of the screen (|x| within 0.995..1.005; the game puts its edges half a pixel
// out, -1.0004 and 0.9996) stays where it is; any other, past the edge too, is
// squeezed towards the centre into the 16:9 block. So what covers the whole
// screen (fades, solid backdrops, the loading pictures, which come as two
// pieces with a seam inside) still covers the whole wider picture, stretched
// across it, and everything else keeps its proportions; a piece that reaches
// past the edge at 16:9 shows a little more of itself at the sides. The same
// down the picture when it is narrower than 16:9 (4:3): the block is then as
// wide as the picture and centred down it. A piece of the layer laid on with
// 96e85b gets its texture coordinates moved the same way as its corners, so it
// still finds its element in the (squeezed) layer. At 16:9 nothing is
// touched. RL_ASPECT_HUD=0 turns it off (stage one: the 2D stretched with the
// picture).
bool Hud2DOn() {
    static const bool off = [] {
        const char* p = std::getenv("RL_ASPECT_HUD");
        return p != nullptr && p[0] == '0';
    }();
    return !off && std::fabs(g_aspect - 16.0f / 9.0f) >= 0.001f;
}
// The centre block: host pixels per game pixel (both ways), its corner, and
// the squeeze of the screen's -1..1 across (kx) and down (ky).
struct CentreBlock {
    double k = 1.0, x0 = 0.0, y0 = 0.0;
    float kx = 1.0f, ky = 1.0f;
};
CentreBlock GetCentreBlock() {
    CentreBlock b;
    const double down = double(g_wide_h) / 720.0;
    b.k = std::min(double(g_wide_w) / 1280.0, down);
    b.x0 = std::floor((double(g_wide_w) - 1280.0 * b.k) * 0.5 + 0.5);
    b.y0 = std::floor((double(g_wide_h) - 720.0 * b.k) * 0.5 + 0.5);
    b.kx = float(1280.0 * b.k / double(g_wide_w));
    b.ky = float(b.k / down);
    return b;
}
// A piece of the race HUD that belongs at an edge of the picture ([Graphics]
// hud_position = edges, rl_hud.cpp) is moved from its place in the block by the
// room beside the block: `side` is -1 for the left edge, 1 for the right, 0
// for the block.
//
// A scissor rectangle of the game's (in its 1280x720 pixels) in the block.
plume::RenderRect CentredRect(const plume::RenderRect& r, int side) {
    const CentreBlock b = GetCentreBlock();
    auto x = [&](int32_t v) { return int32_t(std::floor(b.x0 * (1 + side) + v * b.k + 0.5)); };
    auto y = [&](int32_t v) { return int32_t(std::floor(b.y0 + v * b.k + 0.5)); };
    return plume::RenderRect(x(r.left), y(r.top), x(r.right), y(r.bottom));
}
// A viewport of the game's (in its 1280x720 pixels) in the block.
plume::RenderViewport CentredViewport(const plume::RenderViewport& v, int side) {
    const CentreBlock b = GetCentreBlock();
    return plume::RenderViewport(float(b.x0 * (1 + side) + v.x * b.k), float(b.y0 + v.y * b.k), float(v.width * b.k),
                                 float(v.height * b.k), v.minDepth, v.maxDepth);
}
constexpr uint64_t kVs2D = 0x4a2932a751d9bb63ull;      // the game's 2D
constexpr uint64_t kVsLayer = 0x96e85b58a9ca6823ull;   // the 2D layer laid on the picture
constexpr uint64_t kVsQuad = 0x219c554973579045ull;    // the post chain's quads; once the rev counter's ring
// k2DViewport: the rev counter's ring (the bar that fills with the revs) is the
// one piece of the race HUD not drawn as 2D above: an indexed quad of four
// vertices in a vertex buffer of its own, drawn with the post chain's quad
// shader, its corners already the screen's -1..1 like the 2D's. The buffer may
// be kept converted and shared, so its vertices are left as they are and the
// draw gets a viewport squeezed into the block instead (the same mapping, for
// a piece that touches no edge).
enum Hud2DKind { kNot2D = 0, k2D = 1, k2DLayer = 2, k2DViewport = 3 };
Hud2DKind Hud2DKindOf(uint64_t vs_hash, uint32_t target_width, bool up) {
    if (target_width != 1280) return kNot2D;
    // Corners marked by rl_hud.cpp come off here whatever the picture's shape is.
    if (up && vs_hash == kVs2D && (Hud2DOn() || rl_hud::MarksPossible())) return k2D;
    if (!Hud2DOn()) return kNot2D;
    if (up && vs_hash == kVsLayer) return k2DLayer;
    if (!up && vs_hash == kVsQuad) return k2DViewport;   // still to be checked: HudQuadInside
    return kNot2D;
}
// The quad shader's indexed draw is the HUD's when its buffer is a handful of
// vertices, all inside the screen (the post chain covers it whole).
bool HudQuadInside(const uint8_t* data, uint32_t stride, uint32_t size, int32_t position_offset) {
    if (data == nullptr || stride < 8 || position_offset < 0 || size < stride || size / stride > 16) return false;
    for (uint32_t v = 0; v < size / stride; ++v) {
        for (uint32_t k = 0; k < 2; ++k) {
            const uint32_t w = LoadBE32(data + size_t(v) * stride + uint32_t(position_offset) + 4 * k);
            float c;
            std::memcpy(&c, &w, 4);
            if (!(std::fabs(c) < 0.995f)) return false;
        }
    }
    return true;
}
// RL_PLUME_TRACE_2D=<swap>[,<swap>...]: lists the 2D draws of those frames: the
// shaders, the target, the box the corners cover (in the game's 1280x720
// pixels) and the return addresses up the game's stack, which say what drew it.
bool Trace2DNow() {
    static const std::vector<uint64_t> frames = [] {
        std::vector<uint64_t> list;
        for (const char* p = std::getenv("RL_PLUME_TRACE_2D"); p != nullptr && *p != '\0';) {
            char* end = nullptr;
            list.push_back(std::strtoull(p, &end, 10));
            if (end == p || *end != ',') break;
            p = end + 1;
        }
        return list;
    }();
    return !frames.empty() && std::find(frames.begin(), frames.end(), g_swaps) != frames.end();
}
void Trace2D(const PPCContext& ctx, const uint8_t* base, uint64_t vs, uint64_t ps, uint32_t target_w, uint32_t target_h,
             bool up, const uint8_t* data, uint32_t stride, uint32_t size, uint32_t position) {
    const bool two_d = up && (vs == kVs2D || vs == kVsLayer);
    if (!two_d && !(!up && vs == kVsQuad && size / stride <= 16)) return;
    float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
    for (uint32_t v = 0; v < size / stride; ++v) {
        for (uint32_t k = 0; k < 2; ++k) {
            const float c = LoadBEFloat(data + size_t(v) * stride + position + 4 * k);
            lo[k] = std::min(lo[k], c);
            hi[k] = std::max(hi[k], c);
        }
    }
    std::string callers = fmt::format("{:08X}", uint32_t(ctx.lr));
    uint32_t sp = ctx.r1.u32;
    for (int depth = 0; depth < 12; ++depth) {
        const uint8_t* p = rl_guest_mem::Resolve(base, sp, 4);
        const uint32_t up_sp = p != nullptr ? LoadBE32(p) : 0;
        const uint8_t* r = up_sp > sp ? rl_guest_mem::Resolve(base, up_sp - 8, 4) : nullptr;
        if (r == nullptr) break;
        callers += fmt::format(" {:08X}", LoadBE32(r));
        sp = up_sp;
    }
    REXLOG_WARN("rl_plume: 2D at swap {}: vs {:08X} ps {:08X} {}x{} {} vertices, x {:.0f}..{:.0f} y {:.0f}..{:.0f}, from {}",
                g_swaps, uint32_t(vs >> 32), uint32_t(ps >> 32), target_w, target_h, size / stride,
                (lo[0] + 1.0f) * 640.0f, (hi[0] + 1.0f) * 640.0f, (1.0f - hi[1]) * 360.0f, (1.0f - lo[1]) * 360.0f,
                callers);
}
// The host vertices of such a draw, already converted: position (two floats
// at position) and, for a layer piece, texture coordinates (two floats at
// texcoord, or -1 for none). A corner marked by rl_hud.cpp goes to its edge
// instead: squeezed the same, then moved by the room beside the block. Returns
// the side (-1, 1) when all of the draw went to one, else 0.
int Squeeze2DVertices(uint8_t* vertices, uint32_t count, uint32_t stride, uint32_t position, int32_t texcoord) {
    CentreBlock b;
    if (Hud2DOn()) b = GetCentreBlock();
    int draw_side = 2;   // none seen yet
    // On an edge: within about three game pixels of it. Only ON it: a piece
    // that reaches past the edge (the ring that grows out of the rev counter
    // at a gear change) is squeezed whole, or it would be pulled out of shape.
    auto on_edge = [](float c) {
        const float a = std::fabs(c);
        return a >= 0.995f && a <= 1.005f;
    };
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* v = vertices + size_t(i) * stride;
        float p[2];
        std::memcpy(p, v + position, sizeof(p));
        const int side = p[0] < -0.5f * rl_hud::kMark ? -1 : p[0] > 0.5f * rl_hud::kMark ? 1 : 0;
        p[0] -= float(side) * rl_hud::kMark;
        draw_side = draw_side == 2 || draw_side == side ? side : 0;
        const bool keep_x = side == 0 && on_edge(p[0]), keep_y = on_edge(p[1]);
        if (!keep_x) p[0] = p[0] * b.kx + float(side) * (1.0f - b.kx);
        if (!keep_y) p[1] *= b.ky;
        std::memcpy(v + position, p, sizeof(p));
        if (texcoord >= 0) {
            // Texture coordinates run 0..1 across the layer, down from its top.
            float t[2];
            std::memcpy(t, v + texcoord, sizeof(t));
            if (!keep_x) t[0] = 0.5f + (t[0] - 0.5f) * b.kx;
            if (!keep_y) t[1] = 0.5f + (t[1] - 0.5f) * b.ky;
            std::memcpy(v + texcoord, t, sizeof(t));
        }
    }
    return draw_side == 2 ? 0 : draw_side;
}

struct HostImage {
    std::unique_ptr<plume::RenderTexture> texture;
    uint32_t width = 0, height = 0;   // the game's size; the texture is HostW x HostH of it
    plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
    plume::RenderTextureLayout layout = plume::RenderTextureLayout::UNKNOWN;
    uint32_t slot = 0;    // its slot in the texture heap, for a resolved texture
    bool fresh = true;    // nothing has been drawn or cleared into it yet
    bool is_depth = false;
    bool renderable = false;   // a resolved texture made so that it can be drawn into
    uint64_t generation = 0;   // counts the resolves into it
    // A depth target: the stencil values that may be in it (the last clear's
    // and what draws have written since). A resolved depth image: those of
    // the target it was resolved from, and that target.
    std::vector<uint8_t> stencil_values;
    HostImage* stencil_source = nullptr;
    std::unique_ptr<plume::RenderDescriptorSet> blit_set;   // itself, as the copy shader's source
    std::unique_ptr<plume::RenderTextureView> blit_view;    // a depth target's depth, as a texture
    uint32_t samples = 1;                                   // a pixel (antialiasing)
    bool game_samples = false;   // a target the game multisamples: samples is 1 here with antialiasing off
    std::unique_ptr<HostImage> flat;   // a multisampled colour target's mean, for a resolve that is drawn
};
// Whole images that are being let go while the frame being recorded may use them.
std::vector<HostImage> g_retired_images[2];

const plume::RenderFramebuffer* g_bound_fb = nullptr;
bool g_fb_dirty = true;   // a barrier or a copy came since the framebuffer was set

void Transition(HostImage& image, plume::RenderTextureLayout layout) {
    if (image.layout == layout) return;
    const plume::RenderTextureBarrier barrier(image.texture.get(), layout);
    const bool copy =
        layout == plume::RenderTextureLayout::COPY_SOURCE || layout == plume::RenderTextureLayout::COPY_DEST ||
        layout == plume::RenderTextureLayout::RESOLVE_SOURCE || layout == plume::RenderTextureLayout::RESOLVE_DEST;
    g_cmd->barriers(copy ? plume::RenderBarrierStage::COPY : plume::RenderBarrierStage::GRAPHICS, nullptr, 0,
                    &barrier, 1);
    image.layout = layout;
    g_fb_dirty = true;
}

// The viewport for the renderer's own copy shader. Vulkan's Y runs the other
// way from Direct3D's. The game's shaders are compiled for Vulkan with Y turned
// over (the translator's -fvk-invert-y), so what they draw lands the same way
// up on both; the copy shader is not, and a viewport of negative height (its
// top at the bottom edge) does the same for it.
void SetCopyViewport(const plume::RenderViewport& viewport) {
    if (g_shader_format == plume::RenderShaderFormat::SPIRV) {
        const plume::RenderViewport flipped(viewport.x, viewport.y + viewport.height, viewport.width, -viewport.height,
                                            viewport.minDepth, viewport.maxDepth);
        g_cmd->setViewports(&flipped, 1);
    } else {
        g_cmd->setViewports(&viewport, 1);
    }
}

// Start recording the frame, if it is not being recorded already.
bool OpenFrame() {
    if (g_frame_open) return true;
    if (!InitLocked()) return false;
    g_cmd->begin();
    g_frame_open = true;
    g_bound_fb = nullptr;
    g_fb_dirty = true;
    return true;
}

// ---------------------------------------------------------------- textures

// A texture fetch constant: six dwords of the device structure per sampler.
struct DecodedTexture {
    uint32_t base_address = 0;   // physical
    uint32_t width = 0, height = 0, depth = 1;
    uint32_t dimension = 1;      // 1 = 2D, 2 = 3D, 3 = cube
    uint32_t format = 0;
    uint32_t pitch = 0;          // in units of 32 texels
    bool tiled = false;
    uint32_t endianness = 0;
    uint32_t swizzle = 0;
    uint32_t mag_filter = 1, min_filter = 1;
    uint32_t clamp_x = 0, clamp_y = 0, clamp_z = 0;
    // The smaller copies (mip levels): where they are, which of them the
    // sampler may use and how it moves between them.
    uint32_t mip_address = 0;       // physical; 0 = the texture has one level
    bool packed_mips = false;       // the smallest levels share one image
    uint32_t mip_min_level = 0, mip_max_level = 0;
    uint32_t mip_filter = 0;        // 0 nearest level, 1 between levels, 2 the first level only
    uint32_t aniso_filter = 0;      // 0 off, 1 = 1:1, 2 = 2:1 ... 5 = 16:1
    int32_t lod_bias_32nds = 0;
    int32_t grad_exp_h = 0, grad_exp_v = 0;   // powers of two on the gradients the level is worked out from
    uint32_t border_color = 0;      // 0 black with no alpha, 1 white; for the clamp-to-border modes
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
    out.clamp_z = (d[0] >> 16) & 0x7;
    out.format = d[1] & 0x3F;
    out.endianness = (d[1] >> 6) & 0x3;
    out.base_address = ((d[1] >> 12) & 0xFFFFF) << 12;
    out.dimension = (d[5] >> 9) & 0x3;
    if (out.dimension == 2) {
        out.width = (d[2] & 0x7FF) + 1;
        out.height = ((d[2] >> 11) & 0x7FF) + 1;
        out.depth = ((d[2] >> 22) & 0x3FF) + 1;
    } else {
        out.width = (d[2] & 0x1FFF) + 1;
        out.height = ((d[2] >> 13) & 0x1FFF) + 1;
    }
    out.swizzle = (d[3] >> 1) & 0xFFF;
    out.mag_filter = (d[3] >> 19) & 0x3;
    out.min_filter = (d[3] >> 21) & 0x3;
    out.mip_filter = (d[3] >> 23) & 0x3;
    out.aniso_filter = (d[3] >> 25) & 0x7;
    out.mip_min_level = (d[4] >> 2) & 0xF;
    out.mip_max_level = (d[4] >> 6) & 0xF;
    out.lod_bias_32nds = int32_t(((d[4] >> 12) & 0x3FF) ^ 0x200) - 0x200;
    out.grad_exp_h = int32_t(((d[4] >> 22) & 0x1F) ^ 0x10) - 0x10;
    out.grad_exp_v = int32_t(((d[4] >> 27) & 0x1F) ^ 0x10) - 0x10;
    out.border_color = d[5] & 0x3;
    out.packed_mips = ((d[5] >> 11) & 1) != 0;
    out.mip_address = ((d[5] >> 12) & 0xFFFFF) << 12;
    out.valid = type == 2 && out.base_address != 0;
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

// The same for a tiled volume texture (the SDK's GetTiledOffset3D, which was
// reconstructed from the console library's TileVolume).
int32_t TiledOffset3D(int32_t x, int32_t y, int32_t z, uint32_t pitch, uint32_t height,
                      uint32_t bytes_per_block_log2) {
    pitch = (pitch + 31u) & ~31u;
    height = (height + 31u) & ~31u;
    const int32_t macro_outer = ((y >> 4) + (z >> 2) * int32_t(height >> 4)) * int32_t(pitch >> 5);
    const int32_t macro = ((((x >> 5) + macro_outer) << (bytes_per_block_log2 + 6)) & 0xFFFFFFF) << 1;
    const int32_t micro = (((x & 7) + ((y & 6) << 2)) << (bytes_per_block_log2 + 6)) >> 6;
    const int32_t offset_outer = ((y >> 3) + (z >> 2)) & 1;
    const int32_t offset1 = offset_outer + ((((x >> 3) + (offset_outer << 1)) & 3) << 1);
    const int32_t offset2 = ((macro + (micro & ~15)) << 1) + (micro & 15) +
                            ((z & 3) << (bytes_per_block_log2 + 6)) + ((y & 1) << 4);
    int32_t address = (offset1 & 1) << 3;
    address += (offset2 >> 6) & 7;
    address <<= 3;
    address += offset1 & ~1;
    address <<= 2;
    address += offset2 & ~511;
    address <<= 3;
    address += offset2 & 63;
    return address;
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

// How a 2D texture's bytes lie in guest memory, and what they become.
struct TextureSource {
    plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
    uint32_t block = 1;         // texels along a block's edge
    uint32_t block_bytes = 4;   // bytes of a block in guest memory
    uint32_t block_log2 = 2;
    uint32_t host_block_bytes = 4;
    uint32_t src_blocks = 0;    // blocks in a row of the source
    uint32_t src_row_bytes = 0; // bytes in a row of a source that is not tiled
    uint32_t dst_blocks = 0;    // blocks in a row of the texture
    uint32_t rows = 0;          // rows of blocks
    uint32_t bytes = 0;         // guest memory it spans
};

bool DescribeSource(const DecodedTexture& t, TextureSource& s) {
    constexpr uint32_t kFormat_8 = 2, kFormat_8_8_8_8 = 6, kFormat_DXT1 = 18, kFormat_DXT2_3 = 19, kFormat_DXT4_5 = 20;
    switch (t.format) {
        case kFormat_DXT1: s.format = plume::RenderFormat::BC1_UNORM; s.block = 4; s.block_bytes = 8; s.block_log2 = 3; break;
        case kFormat_DXT2_3: s.format = plume::RenderFormat::BC2_UNORM; s.block = 4; s.block_bytes = 16; s.block_log2 = 4; break;
        case kFormat_DXT4_5: s.format = plume::RenderFormat::BC3_UNORM; s.block = 4; s.block_bytes = 16; s.block_log2 = 4; break;
        case kFormat_8_8_8_8: s.format = plume::RenderFormat::R8G8B8A8_UNORM; break;
        // One byte a texel; its component order spreads it over four.
        case kFormat_8: s.format = plume::RenderFormat::R8G8B8A8_UNORM; s.block_bytes = 1; s.block_log2 = 0; break;
        default: return false;
    }
    s.host_block_bytes = s.block == 4 ? s.block_bytes : 4;
    // A row of the source is the fetch constant's pitch, in blocks, rounded up
    // to a whole 32-block tile, in a texture that is not tiled as well.
    s.src_blocks = ((std::max(t.pitch * 32u, t.width) + s.block - 1) / s.block + 31u) & ~31u;
    s.dst_blocks = (t.width + s.block - 1) / s.block;
    s.rows = (t.height + s.block - 1) / s.block;
    s.src_row_bytes = s.src_blocks * s.block_bytes;
    s.bytes = t.tiled ? TiledSourceBytes(s.src_blocks, s.rows, s.src_blocks, s.block_log2)
                      : s.src_row_bytes * s.rows;
    return true;
}

// ---- mip levels. The rules are the console's, as the SDK's texture code has
// them (src/graphics/pipeline/texture/util.cpp): level 0 lies at the base
// address with the fetch constant's pitch; levels 1 and up lie one after
// another at the mip address, each stored at the power-of-two size of its
// level with rows and row counts rounded up to 32 blocks and the whole to
// 4096 bytes, all faces of a cube's level before the next level. With "packed
// mips" the levels whose shorter side is 16 texels or less share one image
// (the tail), each at a fixed place in it.

uint32_t Log2Floor(uint32_t v) {
    uint32_t r = 0;
    while (v > 1) {
        v >>= 1;
        ++r;
    }
    return r;
}
uint32_t Log2Ceil(uint32_t v) { return v <= 1 ? 0 : Log2Floor(v - 1) + 1; }
uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

// Where level `mip` starts inside the tail image, in blocks (GetPackedMipOffset).
void PackedMipOffset(uint32_t width, uint32_t height, uint32_t block, uint32_t mip, uint32_t& x_blocks,
                     uint32_t& y_blocks) {
    const uint32_t log2_width = Log2Ceil(width), log2_height = Log2Ceil(height);
    const uint32_t log2_size = std::min(log2_width, log2_height);
    const uint32_t tail_first = log2_size > 4 ? log2_size - 4 : 0;
    const uint32_t tail_mip = mip - tail_first;
    uint32_t x = 0, y = 0;
    if (tail_mip < 3) {
        if (log2_width > log2_height) y = 16u >> tail_mip; else x = 16u >> tail_mip;
    } else if (log2_width > log2_height) {
        x = (1u << (log2_width - tail_first)) >> (tail_mip - 2);
    } else {
        y = (1u << (log2_height - tail_first)) >> (tail_mip - 2);
    }
    x_blocks = x / block;
    y_blocks = y / block;
}

// How many levels the fetch constant gives the texture (GetSubresourcesFromFetchConstant).
uint32_t MipLevelCount(const DecodedTexture& t) {
    if (t.mip_address == 0) return 1;
    const uint32_t most = Log2Floor(std::max(t.width, t.height));
    return std::min(t.mip_max_level, most) + 1;
}

struct LevelSource {
    TextureSource s;
    uint32_t address = 0;             // physical, of the stored image
    uint32_t x_off = 0, y_off = 0;    // blocks, inside a shared tail
    uint32_t width = 0, height = 0;   // texels of the level
};

// One level of one face (0 for a 2D texture) of a 2D or cube texture.
bool DescribeLevel(const DecodedTexture& t, uint32_t level, uint32_t face, LevelSource& out) {
    out = LevelSource();
    TextureSource& s = out.s;
    if (!DescribeSource(t, s)) return false;
    if (level >= MipLevelCount(t)) return false;
    const uint32_t faces = t.dimension == 3 ? 6u : 1u;
    if (face >= faces) return false;
    uint32_t tail_first = UINT32_MAX;
    if (t.packed_mips) {
        const uint32_t log2_size = Log2Ceil(std::min(t.width, t.height));
        tail_first = log2_size > 4 ? log2_size - 4 : 0;
    }
    const bool in_tail = level >= tail_first;
    const uint32_t stored = in_tail ? tail_first : level;   // the level whose image holds this one
    const bool is_base = level == 0;
    struct Stride {
        uint32_t row_blocks, row_bytes, rows, slice_bytes;
    };
    auto stride_of = [&](uint32_t lvl, bool base_layout) {
        Stride r;
        uint32_t pitch_texels, height_texels;
        if (base_layout) {
            pitch_texels = std::max(t.pitch * 32u, t.width);
            height_texels = t.height;
        } else {
            pitch_texels = std::max((1u << Log2Ceil(t.width)) >> lvl, 1u);
            height_texels = std::max((1u << Log2Ceil(t.height)) >> lvl, 1u);
        }
        r.row_blocks = AlignUp(AlignUp(pitch_texels, s.block) / s.block, 32);
        r.row_bytes = r.row_blocks * s.block_bytes;
        if (!t.tiled && !base_layout) r.row_bytes = AlignUp(r.row_bytes, 256);
        r.rows = AlignUp(AlignUp(height_texels, s.block) / s.block, 32);
        r.slice_bytes = AlignUp(r.row_bytes * r.rows, 4096);
        return r;
    };
    const Stride st = stride_of(stored, is_base);
    if (is_base) {
        out.address = t.base_address;
    } else {
        uint32_t offset = 0;
        for (uint32_t j = 1; j < stored; ++j) offset += stride_of(j, false).slice_bytes * faces;
        out.address = t.mip_address + offset;
    }
    out.address += face * st.slice_bytes;
    out.width = std::max(t.width >> level, 1u);
    out.height = std::max(t.height >> level, 1u);
    if (in_tail) PackedMipOffset(t.width, t.height, s.block, level, out.x_off, out.y_off);
    s.src_blocks = st.row_blocks;
    s.src_row_bytes = st.row_bytes;
    s.dst_blocks = AlignUp(out.width, s.block) / s.block;
    s.rows = AlignUp(out.height, s.block) / s.block;
    const uint32_t right = out.x_off + s.dst_blocks, bottom = out.y_off + s.rows;
    s.bytes = t.tiled ? TiledSourceBytes(right, bottom, s.src_blocks, s.block_log2)
                      : (bottom - 1) * st.row_bytes + right * s.block_bytes;
    return true;
}

// The levels the host texture gets: from 0 while each can be described, is in
// memory, and (block formats) is whole blocks across and down.
uint32_t UsableLevels(const DecodedTexture& t, const uint8_t* base, uint32_t face_count) {
    static const bool off = std::getenv("RL_PLUME_NO_MIPS") != nullptr;
    const uint32_t count = off ? 1u : MipLevelCount(t);
    uint32_t usable = 0;
    for (uint32_t level = 0; level < count; ++level) {
        bool ok = true;
        for (uint32_t face = 0; face < face_count && ok; ++face) {
            LevelSource l;
            ok = DescribeLevel(t, level, face, l) && PhysicalMemory(base, l.address, l.s.bytes) != nullptr &&
                 (l.s.block == 1 || level == 0 || (l.width % l.s.block == 0 && l.height % l.s.block == 0));
        }
        if (!ok) break;
        ++usable;
    }
    return std::max(usable, 1u);
}

// The texture as rows of host blocks, from its guest bytes.
// A small mip level starts at a block offset inside the image it shares.
void ReadTexture(const DecodedTexture& t, const TextureSource& s, const uint8_t* src, std::vector<uint8_t>& out,
                 uint32_t x_off = 0, uint32_t y_off = 0) {
    const uint32_t row_bytes = s.dst_blocks * s.host_block_bytes;
    out.assign(size_t(row_bytes) * s.rows, 0);
    for (uint32_t y = 0; y < s.rows; ++y) {
        uint8_t* dst_row = out.data() + size_t(y) * row_bytes;
        for (uint32_t x = 0; x < s.dst_blocks; ++x) {
            const uint32_t off =
                t.tiled ? uint32_t(TiledOffset2D(int32_t(x + x_off), int32_t(y + y_off), s.src_blocks, s.block_log2))
                        : s.src_row_bytes * (y + y_off) + (x + x_off) * s.block_bytes;
            if (off + s.block_bytes > s.bytes) continue;
            uint8_t* d = dst_row + size_t(x) * s.host_block_bytes;
            if (s.block == 4) {
                std::memcpy(d, src + off, s.block_bytes);
                continue;
            }
            uint8_t px[4] = {0, 0, 0, 0};
            std::memcpy(px, src + off, s.block_bytes);
            if (s.block_bytes == 4) {
                ApplyEndianSwap(px, 4, t.endianness);
            } else {
                px[1] = px[2] = px[3] = px[0];
            }
            for (uint32_t lane = 0; lane < 4; ++lane) {
                const uint32_t sel = SwizzleLane(t.swizzle, lane);
                d[lane] = sel < 4 ? px[sel] : sel == 4 ? uint8_t(0) : sel == 5 ? uint8_t(255) : px[lane];
            }
        }
    }
    if (s.block == 4) ApplyEndianSwap(out.data(), out.size(), t.endianness);
}

// A hash of some of a texture's bytes, to see that the game has rewritten it
// (a movie frame) without reading all of it.
uint64_t Probe(const uint8_t* src, uint32_t bytes) {
    constexpr uint32_t kWindows = 48, kWindowBytes = 16;
    if (bytes < kWindowBytes) return Fnv(src, bytes);
    const uint32_t span = bytes - kWindowBytes;
    uint64_t h = 1469598103934665603ull;
    for (uint32_t w = 0; w < kWindows; ++w) {
        // Sixteen bytes as two words: a byte at a time this was 3 percent of
        // the frame thread (every texture and kept buffer, once a frame).
        uint64_t a, b;
        const uint8_t* p = src + uint64_t(span) * w / (kWindows - 1);
        std::memcpy(&a, p, 8);
        std::memcpy(&b, p + 8, 8);
        h = (h ^ a) * 1099511628211ull;
        h = (h ^ b ^ (h >> 31)) * 0x9E3779B97F4A7C15ull;
        if (span == 0) break;
    }
    return h;
}

struct CachedTexture {
    std::unique_ptr<plume::RenderTexture> texture;
    std::unique_ptr<plume::RenderTextureView> view;   // a cube's view as a cube
    uint32_t slot = 0;
    uint32_t levels = 1;
    uint64_t probe = 0;
    uint64_t bytes = 0;
    uint64_t seen_frame = UINT64_MAX;
    bool unusable = false;
};
uint64_t g_texture_bytes = 0;   // of the 2D textures read from guest memory
std::unordered_map<uint64_t, CachedTexture> g_texture_cache;      // 2D, by fetch constant
std::unordered_map<uint64_t, CachedTexture> g_texture3d_cache;    // 3D, by fetch constant
std::unordered_map<uint64_t, CachedTexture> g_cube_cache;         // cube, by fetch constant
std::unique_ptr<plume::RenderTextureView> g_default_cube_view;
uint32_t g_next_cube_slot = 1;
std::unordered_map<uint32_t, HostImage> g_resolved;               // by physical address
// A resolved depth buffer seen through a texture that views its memory as 8888
// (see DepthBytesView), by address and component order.
struct DepthView {
    HostImage image;
    HostImage ms;                  // the same with the samples of the depth target it is tested against (antialiasing)
    uint64_t built = UINT64_MAX;   // the generation of the depth image it was made from
    uint32_t order = 0;            // the viewing texture's component order
};
std::map<std::pair<uint32_t, uint32_t>, DepthView> g_depth_views;
uint32_t DepthBytesView(HostImage& depth, const DecodedTexture& t);
std::unique_ptr<plume::RenderTexture> g_default_2d, g_default_3d, g_default_cube;
uint32_t g_next_texture_slot = 1, g_next_texture3d_slot = 1;      // slot 0 of each heap is the default
// Slots of the 2D heap given back: usable again once the frames that may still
// read them have run (the same wait as the retired textures).
std::vector<uint32_t> g_free_texture_slots;
std::vector<uint32_t> g_freed_texture_slots[2];

// A slot of the 2D heap; 0 when there is none left.
uint32_t TakeTextureSlot() {
    if (!g_free_texture_slots.empty()) {
        const uint32_t slot = g_free_texture_slots.back();
        g_free_texture_slots.pop_back();
        return slot;
    }
    if (g_next_texture_slot >= kTextureHeapSize) {
        SayOnce("more textures than the heap holds");
        return 0;
    }
    return g_next_texture_slot++;
}

void ReleaseTextureSlot(uint32_t slot) {
    if (slot != 0) g_freed_texture_slots[g_slot].push_back(slot);
}
std::vector<std::unique_ptr<plume::RenderSampler>> g_samplers;    // by heap slot
std::unordered_map<uint64_t, uint32_t> g_sampler_slot;
uint64_t g_texture_uploads = 0;

// Copy rows of texels (or blocks) into a texture. `depth` slices follow one
// another in `data`. The copy is recorded in the frame set's upload list, which
// runs before the frame's own list: nothing waits for the GPU here.
bool UploadTexture(plume::RenderTexture* texture, plume::RenderFormat format, uint32_t width, uint32_t height,
                   uint32_t depth, const uint8_t* data, uint32_t row_bytes, uint32_t rows, uint32_t texels_per_row_byte_num,
                   uint32_t texels_per_row_byte_den, uint32_t array_index = 0, uint32_t mip_level = 0) {
    // Rows in the staging buffer are padded to the 256 bytes D3D12 asks for.
    const uint32_t padded = (row_bytes + 255u) & ~255u;
    auto staging = g_device->createBuffer(plume::RenderBufferDesc::UploadBuffer(uint64_t(padded) * rows * depth));
    if (staging == nullptr) return false;
    auto* dst = static_cast<uint8_t*>(staging->map());
    if (dst == nullptr) return false;
    for (uint32_t y = 0; y < rows * depth; ++y) {
        std::memcpy(dst + size_t(y) * padded, data + size_t(y) * row_bytes, row_bytes);
    }
    staging->unmap();
    const uint32_t footprint_texels = padded * texels_per_row_byte_num / texels_per_row_byte_den;

    plume::RenderCommandList* list = g_upload_cmds[g_slot].get();
    if (!g_upload_open[g_slot]) {
        list->begin();
        g_upload_open[g_slot] = true;
    }
    const plume::RenderTextureBarrier to_dst(texture, plume::RenderTextureLayout::COPY_DEST);
    list->barriers(plume::RenderBarrierStage::COPY, nullptr, 0, &to_dst, 1);
    list->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(texture, mip_level, array_index),
        plume::RenderTextureCopyLocation::PlacedFootprint(staging.get(), format, width, height, depth,
                                                          footprint_texels));
    const plume::RenderTextureBarrier to_read(texture, plume::RenderTextureLayout::SHADER_READ);
    list->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_read, 1);
    g_retired_buffers[g_slot].push_back(std::move(staging));   // until that frame has run
    ++g_texture_uploads;
    return true;
}

uint64_t TextureKey(const DecodedTexture& t) {
    const uint32_t words[12] = {t.base_address, t.width,       t.height,     t.depth,
                                t.format,       t.pitch,       t.tiled,      t.endianness,
                                t.swizzle,      t.mip_address, t.packed_mips, MipLevelCount(t)};
    return Fnv(words, sizeof(words));
}

// The heap slot of the 2D texture a fetch constant names; 0 (a white texel)
// when it cannot be read. A texture the game resolved into is the host image of
// that resolve; any other is read from guest memory, and read again when a
// sample of its bytes has changed since the frame before.
uint32_t EnsureTexture2D(const DecodedTexture& t, const uint8_t* base) {
    auto resolved = g_resolved.find(t.base_address);
    if (resolved != g_resolved.end() && resolved->second.texture != nullptr && resolved->second.width == t.width &&
        resolved->second.height == t.height) {
        if (resolved->second.format == plume::RenderFormat::R32_FLOAT && t.format == 6) {
            return DepthBytesView(resolved->second, t);
        }
        Transition(resolved->second, plume::RenderTextureLayout::SHADER_READ);
        return resolved->second.slot;
    }
    CachedTexture& entry = g_texture_cache[TextureKey(t)];
    if (entry.unusable || entry.seen_frame == g_swaps) return entry.slot;
    entry.seen_frame = g_swaps;

    LevelSource level0;
    if (!DescribeLevel(t, 0, 0, level0) || t.width > 8192 || t.height > 8192) {
        SayOnce(fmt::format("texture format {} ({}x{}, {})", t.format, t.width, t.height, t.tiled ? "tiled" : "linear"));
        entry.unusable = true;
        return entry.slot;
    }
    const TextureSource& s = level0.s;
    const uint8_t* src = PhysicalMemory(base, level0.address, s.bytes);
    if (src == nullptr) return entry.slot;
    const uint64_t probe = Probe(src, s.bytes);
    // RL_PLUME_REREAD=<width>x<height>: read textures of that size again every
    // frame, whatever the probe says (a test for a change the probe misses).
    static const std::string reread_size = [] {
        const char* p = std::getenv("RL_PLUME_REREAD");
        return std::string(p != nullptr ? p : "");
    }();
    const bool reread = !reread_size.empty() && reread_size == fmt::format("{}x{}", t.width, t.height);
    if (entry.texture != nullptr && probe == entry.probe && !reread) return entry.slot;

    if (entry.texture == nullptr) {
        entry.levels = UsableLevels(t, base, 1);
        entry.texture =
            g_device->createTexture(plume::RenderTextureDesc::Texture2D(t.width, t.height, entry.levels, s.format));
        if (entry.texture == nullptr) {
            entry.unusable = true;
            return entry.slot;
        }
        entry.bytes = uint64_t(s.dst_blocks) * s.host_block_bytes * s.rows;
        if (entry.levels > 1) entry.bytes += entry.bytes / 3;
        g_texture_bytes += entry.bytes;
    }
    std::vector<uint8_t> data;
    for (uint32_t level = 0; level < entry.levels; ++level) {
        LevelSource l;
        if (!DescribeLevel(t, level, 0, l)) break;
        const uint8_t* level_src = level == 0 ? src : PhysicalMemory(base, l.address, l.s.bytes);
        if (level_src == nullptr) break;
        ReadTexture(t, l.s, level_src, data, l.x_off, l.y_off);
        if (level == 0) {
            // RL_PLUME_DUMP_TEXTURE=<width>x<height>: write the first few textures of
            // that size the renderer reads (8888 forms only) as rl_frames/texture_*.ppm.
            static const std::string dump_size = [] {
                const char* p = std::getenv("RL_PLUME_DUMP_TEXTURE");
                return std::string(p != nullptr ? p : "");
            }();
            static uint32_t dumped = 0;
            if (!dump_size.empty() && dumped < 6 && s.block == 1 &&
                dump_size == fmt::format("{}x{}", t.width, t.height)) {
                std::error_code ec;
                std::filesystem::create_directories(rex::filesystem::GetExecutableFolder() / "rl_frames", ec);
                const auto path = rex::filesystem::GetExecutableFolder() / "rl_frames" /
                                  fmt::format("texture_{}_{:08X}_frame{}.ppm", dumped++, t.base_address, g_swaps);
                std::ofstream out(path, std::ios::binary);
                out << "P6\n" << t.width << " " << t.height << "\n255\n";
                for (size_t i = 0; i + 4 <= data.size(); i += 4) {
                    out.write(reinterpret_cast<const char*>(data.data() + i), 3);
                }
                REXLOG_WARN("rl_plume: wrote {} ({} {}, pitch {}, endian {}, order {:03X})", path.string(),
                            t.tiled ? "tiled" : "linear", t.format, t.pitch, t.endianness, t.swizzle);
            }
        }
        if (!UploadTexture(entry.texture.get(), s.format, l.width, l.height, 1, data.data(),
                           l.s.dst_blocks * l.s.host_block_bytes, l.s.rows, l.s.block, l.s.host_block_bytes, 0, level)) {
            return entry.slot;
        }
    }
    entry.probe = probe;
    if (entry.slot == 0) {
        entry.slot = TakeTextureSlot();
        if (entry.slot == 0) return 0;   // tried again at the next frame
        g_texture_set->setTexture(entry.slot, entry.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        if (entry.slot <= 24) {
            REXLOG_WARN("rl_plume: texture {:08X} {}x{} format {} {} in heap slot {}", t.base_address, t.width, t.height,
                        t.format, t.tiled ? "tiled" : "linear", entry.slot);
        }
    }
    return entry.slot;
}

// The same for a volume texture (8888 only so far). The game's colour-grading
// table is one, and it rewrites it, so these are checked every frame too.
uint32_t EnsureTexture3D(const DecodedTexture& t, const uint8_t* base) {
    CachedTexture& entry = g_texture3d_cache[TextureKey(t)];
    if (entry.unusable || entry.seen_frame == g_swaps) return entry.slot;
    entry.seen_frame = g_swaps;
    if (t.format != 6 || t.width > 256 || t.height > 256 || t.depth > 256 || g_next_texture3d_slot >= kTextureHeapSize) {
        SayOnce(fmt::format("volume texture format {} ({}x{}x{})", t.format, t.width, t.height, t.depth));
        entry.unusable = true;
        return entry.slot;
    }
    // Rows are the fetch constant's pitch apart, and slices a whole number of
    // 32-row tiles apart, also in a texture that is not tiled.
    const uint32_t pitch = (std::max(t.pitch * 32u, t.width) + 31u) & ~31u;
    const uint32_t slice_rows = (t.height + 31u) & ~31u;
    const uint32_t bytes = pitch * slice_rows * (t.tiled ? ((t.depth + 3u) & ~3u) : t.depth) * 4u;
    const uint8_t* src = PhysicalMemory(base, t.base_address, bytes);
    if (src == nullptr) return entry.slot;   // its memory may not be there yet
    const uint64_t probe = Fnv(src, bytes);
    if (entry.texture != nullptr && probe == entry.probe) return entry.slot;

    std::vector<uint8_t> data(size_t(t.width) * t.height * t.depth * 4, 0);
    for (uint32_t z = 0; z < t.depth; ++z) {
        for (uint32_t y = 0; y < t.height; ++y) {
            for (uint32_t x = 0; x < t.width; ++x) {
                const uint32_t off = t.tiled ? uint32_t(TiledOffset3D(int32_t(x), int32_t(y), int32_t(z), pitch, t.height, 2))
                                             : ((z * slice_rows + y) * pitch + x) * 4u;
                if (off + 4 > bytes) continue;
                uint8_t px[4];
                std::memcpy(px, src + off, 4);
                ApplyEndianSwap(px, 4, t.endianness);
                uint8_t* d = data.data() + ((size_t(z) * t.height + y) * t.width + x) * 4;
                for (uint32_t lane = 0; lane < 4; ++lane) {
                    const uint32_t sel = SwizzleLane(t.swizzle, lane);
                    d[lane] = sel < 4 ? px[sel] : sel == 4 ? uint8_t(0) : sel == 5 ? uint8_t(255) : px[lane];
                }
            }
        }
    }
    const plume::RenderFormat format = plume::RenderFormat::R8G8B8A8_UNORM;
    if (entry.texture == nullptr) {
        entry.texture = g_device->createTexture(plume::RenderTextureDesc::Texture3D(t.width, t.height, t.depth, 1, format));
        if (entry.texture == nullptr) {
            entry.unusable = true;
            return entry.slot;
        }
    }
    if (!UploadTexture(entry.texture.get(), format, t.width, t.height, t.depth, data.data(), t.width * 4, t.height, 1, 4)) {
        return entry.slot;
    }
    entry.probe = probe;
    if (entry.slot == 0) {
        entry.slot = g_next_texture3d_slot++;
        g_texture3d_set->setTexture(entry.slot, entry.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        REXLOG_WARN("rl_plume: volume texture {:08X} {}x{}x{} {} in heap slot {}", t.base_address, t.width, t.height,
                    t.depth, t.tiled ? "tiled" : "linear", entry.slot);
    }
    return entry.slot;
}

// The same for a cube texture (base level; read once). Its six faces lie one
// after another in guest memory, +X, -X, +Y, -Y, +Z, -Z, which is the host's
// order too; each is laid out like a 2D texture of the face's size and starts
// on a 4 KB boundary. (From the SDK's texture layout code.)
uint32_t EnsureTextureCube(const DecodedTexture& t, const uint8_t* base) {
    CachedTexture& entry = g_cube_cache[TextureKey(t)];
    if (entry.unusable || entry.texture != nullptr) return entry.slot;
    LevelSource level0;
    if (!DescribeLevel(t, 0, 0, level0) || t.width != t.height || t.width > 4096 ||
        g_next_cube_slot >= kTextureHeapSize) {
        SayOnce(fmt::format("cube texture format {} ({}x{})", t.format, t.width, t.height));
        entry.unusable = true;
        return entry.slot;
    }
    const TextureSource& s = level0.s;
    {
        LevelSource last;
        if (!DescribeLevel(t, 0, 5, last) || PhysicalMemory(base, last.address, last.s.bytes) == nullptr) {
            return entry.slot;   // its memory may not be there yet
        }
    }
    entry.unusable = true;
    entry.levels = UsableLevels(t, base, 6);
    auto texture = g_device->createTexture(plume::RenderTextureDesc::Texture(
        plume::RenderTextureDimension::TEXTURE_2D, t.width, t.height, 1, entry.levels, 6, s.format,
        plume::RenderTextureFlag::CUBE));
    if (texture == nullptr) return entry.slot;
    // The upload list may name it already: it is kept until that frame has run.
    const auto give_up = [&] {
        g_retired[g_slot].push_back(std::move(texture));
        return entry.slot;
    };
    std::vector<uint8_t> data;
    for (uint32_t level = 0; level < entry.levels; ++level) {
        for (uint32_t face = 0; face < 6; ++face) {
            LevelSource l;
            if (!DescribeLevel(t, level, face, l)) return give_up();
            const uint8_t* src = PhysicalMemory(base, l.address, l.s.bytes);
            if (src == nullptr) return give_up();
            ReadTexture(t, l.s, src, data, l.x_off, l.y_off);
            if (!UploadTexture(texture.get(), s.format, l.width, l.height, 1, data.data(),
                               l.s.dst_blocks * l.s.host_block_bytes, l.s.rows, l.s.block, l.s.host_block_bytes, face,
                               level)) {
                return give_up();
            }
        }
    }
    entry.view = texture->createTextureView(plume::RenderTextureViewDesc::TextureCube(s.format));
    if (entry.view == nullptr) return give_up();
    entry.texture = std::move(texture);
    entry.unusable = false;
    entry.slot = g_next_cube_slot++;
    g_cube_set->setTexture(entry.slot, entry.texture.get(), plume::RenderTextureLayout::SHADER_READ, entry.view.get());
    REXLOG_WARN("rl_plume: cube texture {:08X} {}x{} format {} {} in heap slot {}", t.base_address, t.width, t.height,
                t.format, t.tiled ? "tiled" : "linear", entry.slot);
    return entry.slot;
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
    // Which levels and how it moves between them matter only when the texture
    // has more than one.
    const bool mips = t.mip_address != 0 && MipLevelCount(t) > 1;
    const uint32_t mip_filter = mips ? t.mip_filter & 3u : 2u;
    const uint32_t min_level = mips ? std::min(t.mip_min_level, MipLevelCount(t) - 1) : 0u;
    const uint32_t bias = mips ? uint32_t(t.lod_bias_32nds) & 0x3FFu : 0u;
    const uint32_t aniso = t.aniso_filter >= 2 && t.aniso_filter <= 5 ? t.aniso_filter : 0u;
    const bool border = t.clamp_x >= 6 || t.clamp_y >= 6 || t.clamp_z >= 6;
    const uint32_t white_border = border && t.border_color == 1 ? 1u : 0u;
    const uint64_t key = uint64_t(mag_point) | (min_point << 1) | (t.clamp_x << 2) | (t.clamp_y << 5) |
                         (t.clamp_z << 8) | (mip_filter << 11) | (min_level << 13) | (aniso << 17) |
                         (uint64_t(bias) << 20) | (uint64_t(white_border) << 30);
    auto it = g_sampler_slot.find(key);
    if (it != g_sampler_slot.end()) return it->second;
    if (g_samplers.size() >= kSamplerHeapSize) return 0;
    plume::RenderSamplerDesc desc;
    desc.magFilter = mag_point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
    desc.minFilter = min_point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
    desc.mipmapMode = mip_filter == 1 ? plume::RenderMipmapMode::LINEAR : plume::RenderMipmapMode::NEAREST;
    desc.minLOD = float(min_level);
    desc.maxLOD = mip_filter == 2 ? float(min_level) + 0.25f : FLT_MAX;
    desc.mipLODBias = mips ? float(t.lod_bias_32nds) / 32.0f : 0.0f;
    desc.borderColor = white_border ? plume::RenderBorderColor::OPAQUE_WHITE : plume::RenderBorderColor::TRANSPARENT_BLACK;
    if (aniso != 0 && !mag_point && !min_point) {
        desc.anisotropyEnabled = true;
        desc.maxAnisotropy = 1u << (aniso - 1);
    }
    desc.addressU = AddressModeFromClamp(t.clamp_x);
    desc.addressV = AddressModeFromClamp(t.clamp_y);
    desc.addressW = AddressModeFromClamp(t.clamp_z);
    // [Graphics] anisotropic_filtering (RL_PLUME_ANISO overrides it): -1 what
    // the game asks for, as above; 0 none; else that much for every filtered
    // texture with mip levels, as the emulated renderer's override does (the
    // SDK's default there is 4, so a picture from it is sharper at a distance
    // than the game's own). Read when a sampler is first made.
    static const int level = [] {
        const char* p = std::getenv("RL_PLUME_ANISO");
        return p != nullptr ? std::atoi(p) : g_aniso_request.load();
    }();
    if (level == 0) {
        desc.anisotropyEnabled = false;
    } else if (level > 1 && mips && mip_filter != 2 && !mag_point && !min_point) {
        desc.anisotropyEnabled = true;
        desc.maxAnisotropy = uint32_t(std::min(level, 16));
    }
    // RL_PLUME_TEST_BIAS=<levels> adds to every level bias: a test.
    static const float test_bias = [] { const char* p = std::getenv("RL_PLUME_TEST_BIAS"); return p ? float(std::atof(p)) : 0.0f; }();
    if (mips) desc.mipLODBias += test_bias;
    auto sampler = g_device->createSampler(desc);
    if (sampler == nullptr) return 0;
    const uint32_t slot = uint32_t(g_samplers.size());
    static const bool log_samplers = std::getenv("RL_PLUME_LOG_SAMPLERS") != nullptr;
    if (log_samplers) {
        REXLOG_WARN("rl_plume: sampler {}: texture {:08X} {}x{} format {} levels {}; mag {} min {} mip {} aniso {} "
                    "lowest level {} highest {} bias {}/32 gradient exponents {} {}",
                    slot, t.base_address, t.width, t.height, t.format, mips ? MipLevelCount(t) : 1, t.mag_filter,
                    t.min_filter, t.mip_filter, t.aniso_filter, t.mip_min_level, t.mip_max_level, t.lod_bias_32nds,
                    t.grad_exp_h, t.grad_exp_v);
    }
    g_sampler_set->setSampler(slot, sampler.get());
    g_samplers.push_back(std::move(sampler));
    g_sampler_slot[key] = slot;
    return slot;
}

// ---------------------------------------------------------------- layout and heaps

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
    g_texture3d_set = textures.create(g_device.get());
    g_cube_set = textures.create(g_device.get());
    g_sampler_set = samplers.create(g_device.get());
    if (g_pipeline_layout == nullptr || g_texture_set == nullptr || g_texture3d_set == nullptr ||
        g_cube_set == nullptr || g_sampler_set == nullptr) {
        REXLOG_WARN("rl_plume: the pipeline layout or the descriptor heaps could not be made");
        return false;
    }

    // Slot 0 of each heap: white, and a plain sampler, for a sampler the
    // renderer could not resolve.
    const plume::RenderFormat rgba = plume::RenderFormat::R8G8B8A8_UNORM;
    const uint8_t white[4 * 6] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    g_default_2d = g_device->createTexture(plume::RenderTextureDesc::Texture2D(1, 1, 1, rgba));
    g_default_3d = g_device->createTexture(plume::RenderTextureDesc::Texture3D(1, 1, 1, 1, rgba));
    g_default_cube = g_device->createTexture(plume::RenderTextureDesc::Texture(
        plume::RenderTextureDimension::TEXTURE_2D, 1, 1, 1, 1, 6, rgba, plume::RenderTextureFlag::CUBE));
    if (g_default_2d == nullptr || g_default_3d == nullptr || g_default_cube == nullptr) return false;
    if (!UploadTexture(g_default_2d.get(), rgba, 1, 1, 1, white, 4, 1, 1, 4) ||
        !UploadTexture(g_default_3d.get(), rgba, 1, 1, 1, white, 4, 1, 1, 4)) {
        return false;
    }
    {
        // The cube is only made readable: nothing samples a cube yet.
        g_upload_cmd->begin();
        const plume::RenderTextureBarrier to_read(g_default_cube.get(), plume::RenderTextureLayout::SHADER_READ);
        g_upload_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_read, 1);
        g_upload_cmd->end();
        const plume::RenderCommandList* lists[] = {g_upload_cmd.get()};
        g_queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, g_upload_fence.get());
        g_queue->waitForCommandFence(g_upload_fence.get());
    }
    g_texture_set->setTexture(0, g_default_2d.get(), plume::RenderTextureLayout::SHADER_READ);
    g_texture3d_set->setTexture(0, g_default_3d.get(), plume::RenderTextureLayout::SHADER_READ);
    g_default_cube_view = g_default_cube->createTextureView(plume::RenderTextureViewDesc::TextureCube(rgba));
    if (g_default_cube_view == nullptr) return false;
    g_cube_set->setTexture(0, g_default_cube.get(), plume::RenderTextureLayout::SHADER_READ, g_default_cube_view.get());
    auto sampler = g_device->createSampler(plume::RenderSamplerDesc());
    if (sampler == nullptr) return false;
    g_sampler_set->setSampler(0, sampler.get());
    g_samplers.push_back(std::move(sampler));

    REXLOG_WARN("rl_plume: pipeline layout and heaps ready");
    g_resources_ok = true;
    return true;
}

// ---------------------------------------------------------------- render targets

// The console's render targets all live in one block of video memory, and a
// surface is a view of it: a place in that memory, a width, a format. The game
// relies on that. It draws through one surface object and goes on through
// another that names the same place (measured at the title: five surface
// objects, one place), expecting to find what the first left there. So a host
// target stands for a place and a shape, not for a surface object: surfaces
// with the same place, size, format and multisampling share one.
std::unordered_map<uint64_t, HostImage> g_targets;
std::map<std::pair<const plume::RenderTexture*, const plume::RenderTexture*>, std::unique_ptr<plume::RenderFramebuffer>>
    g_framebuffers;

const plume::RenderFramebuffer* FramebufferFor(const plume::RenderTexture* color, const plume::RenderTexture* depth) {
    auto& fb = g_framebuffers[std::make_pair(color, depth)];
    if (fb == nullptr) fb = g_device->createFramebuffer(plume::RenderFramebufferDesc(&color, 1, depth));
    return fb.get();
}

// A texture that is being replaced: the frame being recorded may still use it.
void Retire(HostImage& image) {
    for (auto it = g_framebuffers.begin(); it != g_framebuffers.end();) {
        if (it->first.first == image.texture.get()) {
            g_retired_fbs[g_slot].push_back(std::move(it->second));
            it = g_framebuffers.erase(it);
        } else {
            ++it;
        }
    }
    g_retired[g_slot].push_back(std::move(image.texture));
    g_retired_sets[g_slot].push_back(std::move(image.blit_set));
}

// The host format for a colour surface format (RB_COLOR_INFO bits 16-19).
plume::RenderFormat HostColorFormat(uint32_t surface_format) {
    using F = plume::RenderFormat;
    switch (surface_format) {
        case 0: case 1: return F::B8G8R8A8_UNORM;   // 8888, and 8888 with gamma (not converted)
        case 2: case 10: return F::R16G16B16A16_UNORM;   // 2_10_10_10: held with more bits than it has
        case 3: case 12: return F::R16G16B16A16_FLOAT;   // 2_10_10_10 float
        case 4: {
            // 16_16 (see below). RL_PLUME_HALF_SHADOW=1 is the half-float target it had.
            static const bool half = std::getenv("RL_PLUME_HALF_SHADOW") != nullptr;
            return half ? F::R16G16_FLOAT : F::R32G32_FLOAT;
        }
        case 6: return F::R16G16_FLOAT;     // 16_16 float
        case 5: case 7: return F::R16G16B16A16_FLOAT;
        case 14: return F::R32_FLOAT;
        default: return F::UNKNOWN;
    }
}

// The 16_16 and 16_16_16_16 surface formats hold -32 to 32 where a texture of
// the same name holds -1 to 1, so the game resolves them with an exponent bias
// of -5: a texel reads as a 32nd of what was drawn. The host target is a float
// format that holds what was drawn, and the resolve does the scaling (Resolve).

struct DrawTargets {
    HostImage* color = nullptr;
    HostImage* depth = nullptr;
    uint32_t surface_format = 0;
};

// ---------------------------------------------------------------- antialiasing
//
// The game draws its 3D scene into surfaces with 4x multisampling on the console
// (RB_SURFACE_INFO bits 16-17), which a resolve then averages; the passes after it, the
// HUD and the menus have one sample. Without [Graphics] antialiasing the host targets all
// have one. With it those that the game multisamples, and only those, get 2, 4 or 8:
//   - a resolve of colour takes the mean of the samples (Resolve; FlatColour when it is drawn);
//   - a resolve of depth takes the first sample, as does the 8888 view of depth and stencil;
//   - "alpha to mask" (fences, nets) picks samples by the alpha, as on the console, where one
//     sample a pixel makes a cut at one half of it.
// A count the card does not have, or has no memory for, becomes the next lower one.
uint32_t g_aa_asked = 1;     // the request g_aa_samples answers
uint32_t g_aa_samples = 1;   // what a multisampled target is made with
bool g_aa_refused = false;   // GetTarget: the last target could not be made with samples
std::string g_aa_give_up;    // why this count has to go at the next Swap; empty: it need not
// The two counts in one number for the settings menu, on any thread: asked * 16 + in use.
std::atomic<uint32_t> g_aa_outcome{0};
void NoteSamplesInUse() { g_aa_outcome.store(g_aa_asked * 16 + g_aa_samples); }
void ForgetMultisampledPipelines();

uint32_t AskedSamples() {
    const auto parse = [](const char* text) { return uint32_t(std::clamp(std::atoi(text), 1, 8)); };   // "off" is 1
    uint32_t asked = g_aa_request.load();
    // RL_PLUME_AA_SCRIPT="2400:4,2700:off,3000:8" (a test): picks the setting at those swaps,
    // as the menu's row would; the present one stands until the first.
    static const char* const script = std::getenv("RL_PLUME_AA_SCRIPT");
    for (const char* p = script; p != nullptr && *p != 0; p = std::strchr(p, ',')) {
        if (*p == ',') ++p;
        char* end = nullptr;
        const uint64_t at = std::strtoull(p, &end, 10);
        if (end == p || *end != ':') break;
        if (g_swaps >= at) asked = parse(end + 1);
    }
    return asked >= 8 ? 8u : asked >= 4 ? 4u : asked >= 2 ? 2u : 1u;
}

// Lets every picture go that the game multisamples. `idle`: nothing recorded or running uses them; else
// those that were used wait until the frame being recorded has run.
void DropMultisampled(bool idle) {
    if (!idle) {
        for (auto& [key, fb] : g_framebuffers) g_retired_fbs[g_slot].push_back(std::move(fb));
    }
    g_framebuffers.clear();
    const auto let_go = [idle](HostImage& image) {
        if (!idle && image.layout != plume::RenderTextureLayout::UNKNOWN) g_retired_images[g_slot].push_back(std::move(image));
        image = HostImage();
    };
    for (auto it = g_targets.begin(); it != g_targets.end();) {
        if (it->second.game_samples) {   // those made with antialiasing off too: they get samples now
            for (auto& [address, resolved] : g_resolved) {
                if (resolved.stencil_source == &it->second) resolved.stencil_source = nullptr;
            }
            let_go(it->second);
            it = g_targets.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& [key, view] : g_depth_views) let_go(view.ms);
    if (idle) ForgetMultisampledPipelines();
    g_bound_fb = nullptr;
    g_fb_dirty = true;
}

// One count lower: 8, 4, 2, off.
void StepDownAntialiasing(const std::string& why, bool idle) {
    REXLOG_WARN("rl_plume: antialiasing {}x at {}x{} is not possible ({}); {}", g_aa_samples, g_wide_w, g_wide_h, why,
                g_aa_samples > 2 ? "trying the next lower one" : "the picture is drawn without it");
    DropMultisampled(idle);
    g_aa_samples = g_aa_samples > 2 ? g_aa_samples / 2 : 1u;
    NoteSamplesInUse();
}

// The setting, taken up between two frames. What was given up is tried again when the
// setting or the picture's size changes.
void TakeAntialiasing(uint32_t asked) {
    if (asked != g_aa_asked) {
        REXLOG_WARN("rl_plume: antialiasing {}", asked == 1 ? std::string("off") : fmt::format("{}x", asked));
    }
    g_aa_asked = g_aa_samples = asked;
    g_aa_give_up.clear();
    NoteSamplesInUse();
}

// Why a multisampled target cannot be made, or null.
const char* NoSamples(plume::RenderFormat format, uint32_t samples) {
    // RL_TEST_AA_REFUSE=<n>: as if there were no memory for n samples or more; =-<n>: as if the
    // card did not have them.
    static const int refuse = std::getenv("RL_TEST_AA_REFUSE") ? std::atoi(std::getenv("RL_TEST_AA_REFUSE")) : 0;
    if ((g_device->getSampleCountsSupported(format) & samples) == 0 || (refuse < 0 && samples >= uint32_t(-refuse)))
        return "this graphics card does not have it";
    return refuse > 0 && samples >= uint32_t(refuse) ? "no memory for it" : nullptr;
}

HostImage* GetTarget(uint32_t place, uint32_t width, uint32_t height, uint32_t format, uint32_t msaa, bool depth) {
    const uint32_t words[6] = {place, width, height, format, msaa, depth ? 1u : 0u};
    const uint64_t key = Fnv(words, sizeof(words));
    auto it = g_targets.find(key);
    if (it != g_targets.end()) return it->second.texture != nullptr ? &it->second : nullptr;
    HostImage& image = g_targets[key];
    const plume::RenderFormat host = depth ? kDepthFormat : HostColorFormat(format);
    if (host == plume::RenderFormat::UNKNOWN) {
        SayOnce(fmt::format("render target format {}", format));
        return nullptr;
    }
    if (width == 0 || height == 0 || width > 8192 || height > 8192 || g_targets.size() > 96) {
        SayOnce(fmt::format("a render target of {}x{}", width, height));
        return nullptr;
    }
    const uint32_t host_w = HostW(width), host_h = HostH(height);
    const uint32_t samples = msaa != 0 ? g_aa_samples : 1u;
    const char* refused = samples > 1 ? NoSamples(host, samples) : nullptr;
    if (refused == nullptr) {
        image.texture = g_device->createTexture(depth ? plume::RenderTextureDesc::DepthTarget(host_w, host_h, host, samples)
                                                      : plume::RenderTextureDesc::ColorTarget(host_w, host_h, host, samples));
        if (image.texture == nullptr && samples > 1) refused = "no memory for it";
    }
    if (refused != nullptr) {
        g_targets.erase(key);
        g_aa_refused = true;
        StepDownAntialiasing(refused, false);
        return nullptr;
    }
    if (image.texture == nullptr) return nullptr;
    image.samples = samples;
    image.game_samples = msaa != 0;
    image.width = width;
    image.height = height;
    image.format = host;
    image.is_depth = depth;
    REXLOG_WARN("rl_plume: {} target {}: place {:03X}, {}x{}, format {}, multisampling {}{}", depth ? "depth" : "colour",
                g_targets.size(), place, width, height, format, msaa,
                samples > 1 ? fmt::format(", drawn with {} samples a pixel", samples) : std::string());
    return &image;
}

// The targets the device structure says the next draw goes to.
bool FindTargets(const uint8_t* device, const uint8_t* base, DrawTargets& out) {
    const uint32_t surface = LoadBE32(device + dev::kTargets);
    if (!GuestPtr(surface)) {
        SayOnce("a pass with no colour target");
        return false;
    }
    const uint8_t* object = rl_guest_mem::Resolve(base, surface, 0x28);
    if (object == nullptr) return false;
    const uint32_t size = LoadBE32(object + 0x24);
    uint32_t width = (size >> 18) + 1, height = ((size >> 3) & 0x7FFFu) + 1;
    // Inside a tiling bracket the surface is one tile high and the frame is
    // drawn once for every tile; here it is drawn once, into the whole frame.
    if (g_in_tiling && g_tiling_w != 0) {
        width = g_tiling_w;
        height = g_tiling_h;
    }
    const uint32_t surface_info = LoadBE32(device + dev::kSurfaceInfo);
    const uint32_t color_info = LoadBE32(device + dev::kColorInfo), depth_info = LoadBE32(device + dev::kDepthInfo);
    const uint32_t msaa = (surface_info >> 16) & 0x3;
    out.surface_format = (color_info >> 16) & 0xF;
    // Again when antialiasing had to step down: the two have to have the same samples.
    do {
        g_aa_refused = false;
        out.color = GetTarget(color_info & 0xFFF, width, height, out.surface_format, msaa, false);
        if (g_aa_refused) continue;
        if (out.color == nullptr) return false;
        out.depth = nullptr;
        if (GuestPtr(LoadBE32(device + dev::kDepth))) {
            out.depth = GetTarget(depth_info & 0xFFF, width, height, (depth_info >> 16) & 1, msaa, true);
        }
    } while (g_aa_refused);
    return true;
}

// What the draws have set in the frame's command list since the targets were
// last made current: a draw sets again only what differs. Anything else that
// records (a copy between targets, the overlay, a new frame) leaves the
// targets marked as not current, and BindTargets forgets all of this then.
struct Recorded {
    const plume::RenderPipeline* pipeline = nullptr;
    bool layout = false, viewport_valid = false, scissor_valid = false;
    bool viewport_centred = false, scissor_centred = false;   // the game's 2D in the centre block
    int viewport_side = 0, scissor_side = 0;                  // or moved from it to an edge
    plume::RenderViewport viewport;
    plume::RenderRect scissor;
};
Recorded g_rec;

// Make the targets current in the frame's command list.
void BindTargets(const DrawTargets& t) {
    Transition(*t.color, plume::RenderTextureLayout::COLOR_WRITE);
    if (t.depth != nullptr) Transition(*t.depth, plume::RenderTextureLayout::DEPTH_WRITE);
    const plume::RenderFramebuffer* fb =
        FramebufferFor(t.color->texture.get(), t.depth != nullptr ? t.depth->texture.get() : nullptr);
    if (fb != g_bound_fb || g_fb_dirty) {
        g_cmd->setFramebuffer(fb);
        g_bound_fb = fb;
        g_fb_dirty = false;
        g_rec = Recorded();
    }
    // What a target holds before the game first clears or fills it is not
    // defined on the console; here it is black, and depth is far.
    if (t.color->fresh) {
        t.color->fresh = false;
        g_cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
    }
    if (t.depth != nullptr && t.depth->fresh) {
        t.depth->fresh = false;
        g_cmd->clearDepthStencil(true, true, 1.0f, 0);
        t.depth->stencil_values.assign(1, 0);
    }
}

// The physical address, size and format of a texture object's base level.
bool TextureObject(uint32_t texture_ea, const uint8_t* base, DecodedTexture& out) {
    if (!GuestPtr(texture_ea)) return false;
    const uint8_t* fc = rl_guest_mem::Resolve(base, texture_ea + 0x1C, 24);
    if (fc == nullptr) return false;
    out = DecodeTextureFetch(fc);
    // The object holds the address as the game mapped it. In the 0xE0000000
    // view the physical address is one page above the offset.
    const uint32_t va = out.base_address;
    out.base_address = va >= 0xE0000000u ? (va & 0x1FFFFFFFu) + 0x1000u : (va & 0x1FFFFFFFu);
    return out.valid && out.dimension == 1;
}

// ---------------------------------------------------------------- the copy shader

std::unique_ptr<plume::RenderShader> g_blit_vs, g_blit_ps, g_blit_ps_depth_bytes, g_blit_ps_ramp, g_blit_ps_one_sample;
std::unique_ptr<plume::RenderPipelineLayout> g_blit_layout;
std::unique_ptr<plume::RenderSampler> g_blit_point, g_blit_linear;
std::unique_ptr<plume::RenderDescriptorSet> g_blit_point_set, g_blit_linear_set;
// By target format, pixel shader (0 the copy, 1 depth bytes, 2 the copy through the gamma ramp, 3 one sample of
// a multisampled source), stencil test, the target's samples.
std::map<std::tuple<plume::RenderFormat, int, int32_t, uint32_t>, std::unique_ptr<plume::RenderPipeline>> g_blit_pipelines;
// The display gamma ramp the game set, as a texture of 256 entries (see PrepareGammaRamp).
std::unique_ptr<plume::RenderTexture> g_ramp_texture;
std::unique_ptr<plume::RenderDescriptorSet> g_ramp_set;
uint64_t g_ramp_hash = 0;
bool g_ramp_ready = false;
bool g_blit_tried = false, g_blit_ok = false;

plume::RenderDescriptorSetBuilder BlitTextureSet() {
    plume::RenderDescriptorSetBuilder b;
    b.begin();
    b.addTexture(0);
    b.end();
    return b;
}

bool EnsureBlit() {
    if (g_blit_tried) return g_blit_ok;
    g_blit_tried = true;
    const bool spirv = g_shader_format == plume::RenderShaderFormat::SPIRV;
    g_blit_vs = spirv ? g_device->createShader(rl_blit_blobs::kVsSpirv, sizeof(rl_blit_blobs::kVsSpirv), "main_vs",
                                               g_shader_format)
                      : g_device->createShader(rl_blit_blobs::kVsDxil, sizeof(rl_blit_blobs::kVsDxil), "main_vs",
                                               g_shader_format);
    g_blit_ps = spirv ? g_device->createShader(rl_blit_blobs::kPsSpirv, sizeof(rl_blit_blobs::kPsSpirv), "main_ps",
                                               g_shader_format)
                      : g_device->createShader(rl_blit_blobs::kPsDxil, sizeof(rl_blit_blobs::kPsDxil), "main_ps",
                                               g_shader_format);
    g_blit_ps_depth_bytes =
        spirv ? g_device->createShader(rl_blit_blobs::kPsDepthBytesSpirv, sizeof(rl_blit_blobs::kPsDepthBytesSpirv),
                                       "main_ps_depth_bytes", g_shader_format)
              : g_device->createShader(rl_blit_blobs::kPsDepthBytesDxil, sizeof(rl_blit_blobs::kPsDepthBytesDxil),
                                       "main_ps_depth_bytes", g_shader_format);
    g_blit_ps_ramp = spirv ? g_device->createShader(rl_blit_blobs::kPsRampSpirv, sizeof(rl_blit_blobs::kPsRampSpirv),
                                                    "main_ps_ramp", g_shader_format)
                           : g_device->createShader(rl_blit_blobs::kPsRampDxil, sizeof(rl_blit_blobs::kPsRampDxil),
                                                    "main_ps_ramp", g_shader_format);
    g_blit_ps_one_sample =
        spirv ? g_device->createShader(rl_blit_blobs::kPsOneSampleSpirv, sizeof(rl_blit_blobs::kPsOneSampleSpirv),
                                       "main_ps_one_sample", g_shader_format)
              : g_device->createShader(rl_blit_blobs::kPsOneSampleDxil, sizeof(rl_blit_blobs::kPsOneSampleDxil),
                                       "main_ps_one_sample", g_shader_format);
    plume::RenderPipelineLayoutBuilder lb;
    lb.begin(false, false);
    lb.addDescriptorSet(BlitTextureSet());   // space0: the source
    plume::RenderDescriptorSetBuilder smp;
    smp.begin();
    smp.addSampler(0);
    smp.end();
    lb.addDescriptorSet(smp);                // space1: how it is filtered
    lb.addDescriptorSet(BlitTextureSet());   // space2: the gamma ramp (the last step into the window only)
    lb.addPushConstant(0, 2, 8 * sizeof(float), plume::RenderShaderStageFlag::PIXEL);
    lb.end();
    g_blit_layout = lb.create(g_device.get());
    plume::RenderSamplerDesc sd;
    sd.addressU = sd.addressV = sd.addressW = plume::RenderTextureAddressMode::CLAMP;
    sd.mipmapMode = plume::RenderMipmapMode::NEAREST;
    g_blit_linear = g_device->createSampler(sd);
    sd.minFilter = sd.magFilter = plume::RenderFilter::NEAREST;
    g_blit_point = g_device->createSampler(sd);
    g_blit_point_set = smp.create(g_device.get());
    g_blit_linear_set = smp.create(g_device.get());
    if (g_blit_vs == nullptr || g_blit_ps == nullptr || g_blit_ps_depth_bytes == nullptr || g_blit_layout == nullptr || g_blit_linear == nullptr ||
        g_blit_point == nullptr || g_blit_point_set == nullptr || g_blit_linear_set == nullptr) {
        REXLOG_WARN("rl_plume: the copy shader could not be set up");
        return false;
    }
    g_blit_point_set->setSampler(0, g_blit_point.get());
    g_blit_linear_set->setSampler(0, g_blit_linear.get());
    g_blit_ok = true;
    return true;
}

// Draw a rectangle of `source` over the viewport of the framebuffer, each texel
// multiplied by `scale`; or, with `depth_bytes`, depth turned into the bytes of
// a depth and stencil word (blit.hlsl). The framebuffer's texture is already
// writable.
// With `stencil_test` not negative the framebuffer has a depth and stencil
// target too, and only pixels whose stencil is that value are drawn. `samples` is the
// framebuffer's. A multisampled source gives its first sample.
bool Blit(HostImage& source, const plume::RenderFramebuffer* fb, plume::RenderFormat fb_format,
          const plume::RenderViewport& viewport, const float uv_rect[4], float scale, bool linear,
          bool depth_bytes = false, float stencil = 0.0f, uint32_t order = 0, int32_t stencil_test = -1,
          bool ramp = false, uint32_t samples = 1) {
    if (!EnsureBlit() || fb == nullptr) return false;
    if (ramp && (g_blit_ps_ramp == nullptr || g_ramp_set == nullptr)) ramp = false;
    const int shader = depth_bytes ? 1 : ramp ? 2 : source.samples > 1 ? 3 : 0;
    auto& pipeline = g_blit_pipelines[std::make_tuple(fb_format, shader, stencil_test, samples)];
    if (pipeline == nullptr) {
        plume::RenderGraphicsPipelineDesc desc;
        desc.pipelineLayout = g_blit_layout.get();
        desc.vertexShader = g_blit_vs.get();
        desc.pixelShader = shader == 1   ? g_blit_ps_depth_bytes.get()
                           : shader == 2 ? g_blit_ps_ramp.get()
                           : shader == 3 ? g_blit_ps_one_sample.get()
                                         : g_blit_ps.get();
        if (desc.pixelShader == nullptr) return false;
        desc.multisampling = plume::RenderMultisampling(samples);
        desc.renderTargetFormat[0] = fb_format;
        desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
        desc.renderTargetCount = 1;
        desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
        if (stencil_test >= 0) {
            desc.depthTargetFormat = kDepthFormat;
            desc.stencilEnabled = true;
            desc.stencilReference = uint32_t(stencil_test);
            desc.stencilReadMask = 0xFF;
            desc.stencilWriteMask = 0;
            desc.stencilFrontFace.compareFunction = plume::RenderComparisonFunction::EQUAL;
            desc.stencilBackFace = desc.stencilFrontFace;
        }
        pipeline = g_device->createGraphicsPipeline(desc);
        if (pipeline == nullptr) {
            REXLOG_WARN("rl_plume: the copy pipeline for format {} could not be made", static_cast<uint32_t>(fb_format));
            return false;
        }
    }
    if (source.blit_set == nullptr) {
        source.blit_set = BlitTextureSet().create(g_device.get());
        if (source.blit_set == nullptr) return false;
        if (source.is_depth) {
            // A depth and stencil texture has no default view as a texture:
            // name its depth plane. (Without this D3D12 drops the device.)
            source.blit_view = source.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(source.format));
            if (source.blit_view == nullptr) {
                source.blit_set.reset();
                return false;
            }
            source.blit_set->setTexture(0, source.texture.get(), plume::RenderTextureLayout::DEPTH_READ,
                                        source.blit_view.get());
        } else {
            source.blit_set->setTexture(0, source.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        }
    }
    // A depth target is read as a texture in its read-only depth layout.
    Transition(source, source.is_depth ? plume::RenderTextureLayout::DEPTH_READ : plume::RenderTextureLayout::SHADER_READ);
    g_cmd->setFramebuffer(fb);
    g_bound_fb = nullptr;
    g_fb_dirty = true;
    const float params[8] = {uv_rect[0], uv_rect[1], uv_rect[2], uv_rect[3],
                             depth_bytes ? stencil : scale, depth_bytes ? float(order) : scale, scale, scale};
    const plume::RenderRect scissor(int32_t(viewport.x), int32_t(viewport.y), int32_t(viewport.x + viewport.width),
                                    int32_t(viewport.y + viewport.height));
    g_cmd->setPipeline(pipeline.get());
    g_cmd->setGraphicsPipelineLayout(g_blit_layout.get());
    g_cmd->setGraphicsPushConstants(0, params, 0, sizeof(params));
    g_cmd->setGraphicsDescriptorSet(source.blit_set.get(), 0);
    g_cmd->setGraphicsDescriptorSet(linear ? g_blit_linear_set.get() : g_blit_point_set.get(), 1);
    if (ramp) g_cmd->setGraphicsDescriptorSet(g_ramp_set.get(), 2);
    SetCopyViewport(viewport);
    g_cmd->setScissors(&scissor, 1);
    g_cmd->drawInstanced(3, 1, 0, 0);
    return true;
}

// The display gamma ramp. The game sets one (D3DDevice_SetGammaRamp) and the
// library keeps it in the device structure at +15280: red, green and blue, 256
// entries of 16 bits each, of which the console's display hardware uses the top
// ten. The console applies it as the picture leaves for the screen, so it is
// in no picture the game draws: here it goes into the last copy into the
// window. Rally's ramp lifts the middle (128 shows as 140). Returns whether
// there is a ramp to apply; false for one that changes nothing.
// [Graphics] gamma_ramp = off, or RL_PLUME_NO_GAMMA=1 for one run, leaves it out.
bool PrepareGammaRamp(const uint8_t* device) {
    static const bool env_off = std::getenv("RL_PLUME_NO_GAMMA") != nullptr;
    const bool off = env_off || !g_gamma_ramp_request.load();
    static bool said_off = false;
    if (off != said_off) {
        said_off = off;
        REXLOG_WARN("rl_plume: display gamma ramp {}", off ? "off" : "on");
    }
    if (off || device == nullptr || !EnsureBlit() || g_blit_ps_ramp == nullptr) return false;
    const uint8_t* ramp = device + 15280;
    const uint64_t hash = Fnv(ramp, 1536);
    if (hash == g_ramp_hash && g_ramp_texture != nullptr) return g_ramp_ready;
    g_ramp_hash = hash;
    g_ramp_ready = false;
    float texels[256][4];
    bool changes_something = false;
    for (uint32_t i = 0; i < 256; ++i) {
        for (uint32_t c = 0; c < 3; ++c) {
            const uint8_t* e = ramp + c * 512 + i * 2;
            const uint32_t ten = ((uint32_t(e[0]) << 8) | e[1]) >> 6;
            texels[i][c] = float(ten) / 1023.0f;
            if (std::fabs(texels[i][c] - float(i) / 255.0f) > 1.5f / 255.0f) changes_something = true;
        }
        texels[i][3] = 1.0f;
    }
    // A ramp of zeros is a device that has not been given one yet.
    if (!changes_something || texels[255][0] + texels[255][1] + texels[255][2] < 0.5f) return false;
    const plume::RenderFormat format = plume::RenderFormat::R32G32B32A32_FLOAT;
    if (g_ramp_texture == nullptr) {
        g_ramp_texture = g_device->createTexture(plume::RenderTextureDesc::Texture2D(256, 1, 1, format));
        g_ramp_set = BlitTextureSet().create(g_device.get());
        if (g_ramp_texture == nullptr || g_ramp_set == nullptr) {
            g_ramp_texture.reset();
            g_ramp_set.reset();
            return false;
        }
        g_ramp_set->setTexture(0, g_ramp_texture.get(), plume::RenderTextureLayout::SHADER_READ);
    }
    if (!UploadTexture(g_ramp_texture.get(), format, 256, 1, 1, reinterpret_cast<const uint8_t*>(texels), sizeof(texels),
                       1, 1, 16)) {
        return false;
    }
    REXLOG_WARN("rl_plume: display gamma ramp: 64 shows as {:.0f}, 128 as {:.0f}, 192 as {:.0f}", texels[64][0] * 255.0f,
                texels[128][0] * 255.0f, texels[192][0] * 255.0f);
    g_ramp_ready = true;
    return true;
}

// The multisampled picture BuildDepthView needs beside a depth target with samples. False
// when there is none to be had: antialiasing then steps down at the next Swap.
bool MakeMultisampledView(HostImage& ms, const HostImage& image, uint32_t samples) {
    if (ms.texture != nullptr && ms.width == image.width && ms.height == image.height && ms.samples == samples) return true;
    if (ms.texture != nullptr) g_retired_images[g_slot].push_back(std::move(ms));
    ms = HostImage();
    ms.texture = g_device->createTexture(
        plume::RenderTextureDesc::ColorTarget(HostW(image.width), HostH(image.height), image.format, samples));
    if (ms.texture == nullptr) {
        g_aa_give_up = "no memory for a copy of the depth";
        return false;
    }
    ms.width = image.width;
    ms.height = image.height;
    ms.format = image.format;
    ms.samples = samples;
    return true;
}

// The game resolves depth into a 24_8 texture and also reads that memory
// through a second texture that calls it 8888 (measured: the pass that carries
// the stencil value on in the picture's alpha). The host image of the resolve
// is one float; this makes, and keeps up to date, the 8888 the console would
// see there, and gives its heap slot.
void BuildDepthView(DepthView& view, HostImage& depth) {
    HostImage& image = view.image;
    Transition(image, plume::RenderTextureLayout::COLOR_WRITE);
    const plume::RenderViewport viewport =
        HostViewport(plume::RenderViewport(0.0f, 0.0f, float(image.width), float(image.height)));
    const float whole[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    HostImage* ds = depth.stencil_source;
    bool ok = false;
    if (ds != nullptr && ds->texture != nullptr && ds->width == image.width && ds->height == image.height && !depth.stencil_values.empty()) {
        // Once for every stencil value that may be there, where it is there:
        // the view with the depth and stencil target behind it, tested and not
        // written. (The target stays in its writable layout: plume's read-only
        // depth view leaves stencil writable, which the read-only layout does
        // not allow.)
        Transition(*ds, plume::RenderTextureLayout::DEPTH_WRITE);
        // With antialiasing the target has samples, so the view is made with as many first,
        // and gets the first of them.
        HostImage& made = ds->samples > 1 ? view.ms : image;
        if (ds->samples > 1 && !MakeMultisampledView(view.ms, image, ds->samples)) return;
        const plume::RenderFramebuffer* fb = FramebufferFor(made.texture.get(), ds->texture.get());
        ok = fb != nullptr;
        if (ok && ds->samples > 1) {
            Transition(made, plume::RenderTextureLayout::COLOR_WRITE);
            g_cmd->setFramebuffer(fb);
            g_bound_fb = nullptr;
            g_fb_dirty = true;
            g_cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
        }
        for (uint8_t value : depth.stencil_values) {
            ok = ok && Blit(depth, fb, image.format, viewport, whole, 1.0f, false, true, float(value) / 255.0f,
                            view.order, int32_t(value), false, ds->samples);
        }
        if (ds->samples > 1) {
            ok = ok && Blit(made, FramebufferFor(image.texture.get(), nullptr), image.format, viewport, whole, 1.0f, false);
        }
    } else {
        const float stencil = depth.stencil_values.empty() ? 0.0f : float(depth.stencil_values.front()) / 255.0f;
        ok = Blit(depth, FramebufferFor(image.texture.get(), nullptr), image.format, viewport, whole, 1.0f, false, true,
                  stencil, view.order);
    }
    if (ok) view.built = depth.generation;
}

uint32_t DepthBytesView(HostImage& depth, const DecodedTexture& t) {
    DepthView& view = g_depth_views[std::make_pair(t.base_address, t.swizzle)];
    HostImage& image = view.image;
    const plume::RenderFormat format = plume::RenderFormat::R8G8B8A8_UNORM;
    if (image.texture == nullptr || image.width != depth.width || image.height != depth.height) {
        // A new picture gets a new slot: draws already recorded, or in the
        // frame still running, read the old one through the old slot.
        if (image.texture != nullptr) {
            Retire(image);
            ReleaseTextureSlot(image.slot);
            image.slot = 0;
        }
        auto texture = g_device->createTexture(
            plume::RenderTextureDesc::ColorTarget(HostW(depth.width), HostH(depth.height), format));
        if (texture == nullptr) return 0;
        image.slot = TakeTextureSlot();
        if (image.slot == 0) return 0;
        image.texture = std::move(texture);
        image.width = depth.width;
        image.height = depth.height;
        image.format = format;
        image.layout = plume::RenderTextureLayout::UNKNOWN;
        image.renderable = true;
        g_texture_set->setTexture(image.slot, image.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        view.built = UINT64_MAX;
        view.order = t.swizzle;
        REXLOG_WARN("rl_plume: depth at {:08X} is also read as 8888 (component order {:03X}); heap slot {}",
                    t.base_address, t.swizzle, image.slot);
    }
    // Normally made at the resolve (see Resolve), while the stencil it reads
    // is still the scene's; here only the first time a view is asked for.
    if (view.built != depth.generation) BuildDepthView(view, depth);
    Transition(image, plume::RenderTextureLayout::SHADER_READ);
    return image.slot;
}

// ---------------------------------------------------------------- vertex layouts and pipelines

// One element of the declaration that the vertex shader reads: where it is in
// the guest's vertex and where it goes in the host's.
struct ElementPlan {
    uint32_t slot = 0;         // which of the layout's streams
    uint32_t src_offset = 0, src_bytes = 0, endian = 0;
    uint32_t dst_offset = 0;
    uint32_t type = 0;         // the declaration type
    FeedKind kind = kFeedCopy;
    uint32_t float_components = 0;
    bool position = false;
    bool texcoord0 = false;   // the first texture coordinates (Squeeze2DVertices)
};

// How a vertex shader is fed from a declaration. The host vertex holds only
// what the shader reads, packed, one buffer for each stream of the guest's.
struct VertexLayout {
    bool ok = false;
    uint64_t id = 0;
    uint32_t vs_spec = 0;
    std::vector<ElementPlan> plan;
    std::vector<uint32_t> streams;        // guest stream number of each slot
    std::vector<uint32_t> host_strides;   // bytes of a host vertex in each slot
    // On the console a shader starts with the vertex's number in a register and
    // fetches the record it likes. Here the vertices are laid out for it before
    // the draw: vertex n gets record n / divisor of the slot's stream, and, for
    // the shaders that compute with it, the number n itself as one more float.
    // (The dust: one record a puff, four vertices, number / 4 the record and the
    // rest the corner.) `gathered`: either applies, so the vertices cannot
    // be a buffer converted as it is.
    std::vector<uint32_t> divisors;
    bool gathered = false;
    int32_t number_slot = -1;
    uint32_t number_offset = 0;
    std::vector<plume::RenderInputElement> elements;
    std::vector<plume::RenderInputSlot> slots;
};
std::unordered_map<uint64_t, VertexLayout> g_layouts;

const VertexLayout& GetLayout(const ShaderRecord& vs, const Decl& decl) {
    const uint64_t words[2] = {vs.hash, decl.content_hash};
    const uint64_t h = Fnv(words, sizeof(words));
    auto it = g_layouts.find(h);
    if (it != g_layouts.end()) return it->second;
    VertexLayout& out = g_layouts[h];
    out.id = h;
    bool packed = false, unpacked_bits = false;
    for (uint32_t i = 0; i < vs.elements.size(); ++i) {
        const FileElement& fe = vs.elements[i];
        const DeclElement* found = nullptr;
        for (const DeclElement& de : decl.elements) {
            if (de.usage == fe.usage && de.usage_index == fe.usage_index) found = &de;
        }
        if (found == nullptr) {
            SayOnce(fmt::format("vertex shader {:016x} reads {}{}, which the declaration does not have", vs.hash,
                                SemanticName(fe.usage), fe.usage_index));
            return out;
        }
        VertexFeed feed;
        if (!DescribeFeed(found->type, fe.usage, feed)) {
            SayOnce(fmt::format("vertex declaration type {:08X} for {}{}", found->type, SemanticName(fe.usage),
                                fe.usage_index));
            return out;
        }
        const bool bits_usage = fe.usage == 3 || fe.usage == 6 || fe.usage == 7;
        packed = packed || feed.packed_normal;
        unpacked_bits = unpacked_bits || (bits_usage && !feed.packed_normal);
        uint32_t slot = UINT32_MAX;
        for (uint32_t s = 0; s < out.streams.size(); ++s) {
            if (out.streams[s] == found->stream) slot = s;
        }
        if (slot == UINT32_MAX) {
            if (out.streams.size() >= 8 || found->stream >= 16) {
                SayOnce("a vertex declaration with more than eight streams");
                return out;
            }
            slot = uint32_t(out.streams.size());
            out.streams.push_back(found->stream);
            out.host_strides.push_back(0);
            out.divisors.push_back(fe.divisor);
        }
        if (fe.divisor == 0 || fe.divisor != out.divisors[slot]) {
            SayOnce(fmt::format("vertex shader {:016x} fetches from stream {} by an index this renderer cannot follow",
                                vs.hash, found->stream));
            return out;
        }
        out.gathered = out.gathered || fe.divisor != 1;
        ElementPlan e;
        e.slot = slot;
        e.src_offset = found->offset;
        e.src_bytes = feed.src_bytes;
        e.endian = (found->type >> 6) & 0x3;
        e.dst_offset = out.host_strides[slot];
        e.type = found->type;
        e.kind = feed.kind;
        e.float_components = feed.float_components;
        e.position = fe.usage == 0 && fe.usage_index == 0;
        e.texcoord0 = fe.usage == 5 && fe.usage_index == 0;
        out.host_strides[slot] += (feed.dst_bytes + 3u) & ~3u;
        out.plan.push_back(e);
        out.elements.emplace_back(SemanticName(fe.usage), fe.usage_index, VulkanLocation(fe.usage, fe.usage_index),
                                  feed.format, slot, e.dst_offset);
    }
    // The shader's "packed normal" switch is one for all its normals, tangents
    // and binormals.
    if (packed && unpacked_bits) {
        SayOnce(fmt::format("vertex shader {:016x} with packed and unpacked normals in one declaration", vs.hash));
        return out;
    }
    out.vs_spec = packed ? kSpecR11G11B10Normal : 0u;
    if ((vs.flags & kFlagVertexNumber) != 0 && !out.streams.empty()) {
        out.gathered = true;
        out.number_slot = 0;
        out.number_offset = out.host_strides[0];
        out.host_strides[0] += 4;
        // The translator's rule for its place in Vulkan (shader_recompiler.cpp):
        // the lowest the other inputs leave free, always one of the 16 every
        // device has. A shader with none free comes without the flag.
        uint32_t taken = 0;
        for (const FileElement& fe : vs.elements) taken |= 1u << VulkanLocation(fe.usage, fe.usage_index);
        out.elements.emplace_back("VERTEXNUMBER", 0, uint32_t(std::countr_one(taken)), plume::RenderFormat::R32_FLOAT, 0,
                                  out.number_offset);
    }
    for (uint32_t s = 0; s < out.streams.size(); ++s) out.slots.emplace_back(s, out.host_strides[s]);
    out.ok = !out.streams.empty();
    // RL_PLUME_LOG_LAYOUTS=1: say how each vertex shader is fed.
    static const bool log_layouts = std::getenv("RL_PLUME_LOG_LAYOUTS") != nullptr;
    if (log_layouts) {
        std::string text;
        for (size_t i = 0; i < out.plan.size(); ++i) {
            const ElementPlan& e = out.plan[i];
            const FileElement& fe = vs.elements[i];
            text += fmt::format(" [{}{} stream {} +{} type {:08X} {} shader order {:03X}]", SemanticName(fe.usage),
                                fe.usage_index, out.streams[e.slot], e.src_offset, e.type,
                                e.kind == kFeedCopy ? "as it is" : e.kind == kFeedFloats ? "to floats" : "to float bits",
                                fe.swizzle);
        }
        if (out.number_slot >= 0) text += " [vertex number]";
        for (uint32_t s = 0; s < out.streams.size(); ++s) {
            if (out.divisors[s] != 1) text += fmt::format(" [stream {}: record = vertex number / {}]", out.streams[s], out.divisors[s]);
        }
        REXLOG_WARN("rl_plume: layout vs {:016x} spec {}:{}", vs.hash, out.vs_spec, text);
    }
    return out;
}

struct Pipeline {
    std::unique_ptr<plume::RenderPipeline> pipeline;
    bool tried = false;
    uint32_t samples = 1;
};
std::unordered_map<uint64_t, Pipeline> g_pipelines;

struct PipelineKey {
    uint64_t vs, ps, decl;
    uint32_t vs_spec, ps_spec, strip, blend, depth, stencil, mask, color_format, has_depth, cull, samples, alpha_to_coverage;
};

// Antialiasing was changed: the pipelines for its targets go with them. (Nothing uses them.)
void ForgetMultisampledPipelines() {
    for (auto it = g_pipelines.begin(); it != g_pipelines.end();) {
        it = it->second.samples > 1 ? g_pipelines.erase(it) : std::next(it);
    }
    g_rec = Recorded();
}

// RL_TEST_AA_PIPELINE=8:3: as if no pipeline with 8 samples could be made after the third.
bool RefusePipelineTest(uint32_t samples) {
    static uint32_t made = 0;
    static const char* const test = std::getenv("RL_TEST_AA_PIPELINE");
    unsigned count = 0, after = 0;
    if (test == nullptr || std::sscanf(test, "%u:%u", &count, &after) != 2 || samples != count) return false;
    return ++made > after;
}

plume::RenderPipeline* GetPipeline(const PipelineKey& key, const ShaderRecord& vs, const ShaderRecord& ps,
                                   const VertexLayout& layout) {
    Pipeline& out = g_pipelines[Fnv(&key, sizeof(key))];
    if (out.tried) return out.pipeline.get();
    out.tried = true;
    out.samples = key.samples;
    plume::RenderShader* vs_shader = GetShader(vs, key.vs_spec);
    plume::RenderShader* ps_shader = GetShader(ps, key.ps_spec);
    if (vs_shader == nullptr || ps_shader == nullptr) return nullptr;

    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipeline_layout.get();
    desc.vertexShader = vs_shader;
    desc.pixelShader = ps_shader;
    desc.inputSlots = layout.slots.data();
    desc.inputSlotsCount = uint32_t(layout.slots.size());
    desc.inputElements = layout.elements.data();
    desc.inputElementsCount = uint32_t(layout.elements.size());
    desc.renderTargetFormat[0] = static_cast<plume::RenderFormat>(key.color_format);
    desc.renderTargetBlend[0] = BlendDescFromControl(key.blend, uint8_t(key.mask & 0xF));
    desc.renderTargetCount = 1;
    if (key.has_depth != 0) {
        desc.depthTargetFormat = kDepthFormat;
        ApplyDepthControl(desc, key.depth, key.stencil);
    }
    desc.primitiveTopology = key.strip != 0 ? plume::RenderPrimitiveTopology::TRIANGLE_STRIP
                                            : plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    // PA_SU_SC_MODE_CNTL: bit 0 culls front faces, bit 1 back faces, and bit 2
    // says which winding is the front (set: clockwise). The guest's clip space
    // and the host's wind the same way on the screen.
    if ((key.cull & 3u) == 3u) {
        SayOnce("a draw that culls both faces");
    } else if ((key.cull & 3u) != 0) {
        desc.cullMode = (key.cull & 1u) != 0 ? plume::RenderCullMode::FRONT : plume::RenderCullMode::BACK;
        desc.frontFace = (key.cull & 4u) != 0 ? plume::RenderFrontFace::CLOCKWISE
                                              : plume::RenderFrontFace::COUNTER_CLOCKWISE;
    }
    // Vulkan takes the shaders' switches here; the DXIL has them compiled in.
    const plume::RenderSpecConstant spec(0, (key.vs_spec & vs.spec_mask) | (key.ps_spec & ps.spec_mask));
    if (g_shader_format == plume::RenderShaderFormat::SPIRV) {
        desc.specConstants = &spec;
        desc.specConstantsCount = 1;
    }
    desc.multisampling = plume::RenderMultisampling(key.samples);
    desc.alphaToCoverageEnabled = key.alpha_to_coverage != 0;
    if (key.samples <= 1 || !RefusePipelineTest(key.samples)) out.pipeline = g_device->createGraphicsPipeline(desc);
    if (out.pipeline == nullptr && key.samples > 1) {
        // The samples' fault only if it can be made without them.
        desc.multisampling = plume::RenderMultisampling();
        desc.alphaToCoverageEnabled = false;
        if (g_device->createGraphicsPipeline(desc) != nullptr) {
            g_aa_give_up = "a pipeline for it could not be made";
            return nullptr;
        }
    }
    if (out.pipeline == nullptr) {
        std::string inputs;
        for (size_t i = 0; i < layout.elements.size(); ++i) {
            const auto& e = layout.elements[i];
            inputs += fmt::format(" [{}{} format {} slot {} +{} from type {:08X}]", e.semanticName, e.semanticIndex,
                                  static_cast<uint32_t>(e.format), e.slotIndex, e.alignedByteOffset,
                                  i < layout.plan.size() ? layout.plan[i].type : 0u);   // the vertex number has no plan
        }
        REXLOG_WARN("rl_plume: pipeline for {:016x} + {:016x} could not be made: specs {}/{}, target format {}, depth {}, "
                    "blend {:08X}, cull {}, inputs:{}",
                    vs.hash, ps.hash, key.vs_spec, key.ps_spec, key.color_format,
                    key.has_depth != 0 ? fmt::format("{:08X} stencil {:06X}", key.depth, key.stencil) : std::string("none"),
                    key.blend, key.cull, inputs);
    } else if (g_pipelines.size() <= 24) {
        REXLOG_WARN("rl_plume: pipeline {}: vs {:016x} ps {:016x}, {} inputs in {} streams, blend {:08X}, depth {}",
                    g_pipelines.size(), vs.hash, ps.hash, layout.elements.size(), layout.streams.size(), key.blend,
                    key.has_depth != 0 ? fmt::format("{:08X}", key.depth) : std::string("none"));
    }
    return out.pipeline.get();
}

// ---------------------------------------------------------------- shader constants

// Float constants reach the GPU two ways. The setter functions write the
// device structure, which the library flushes at the next draw. And
// D3DDevice_GpuBeginShaderConstantF4 hands the game a place in the command
// stream to write a run of constants itself, which the device structure never
// sees (the game's main way of setting per-object constants: several hundred
// calls a frame in a race). The registers then hold whichever came last, so
// the direct runs are kept here and laid over the device's copy until a setter
// names the same register again.
struct DirectRun {
    uint32_t pixel = 0, start = 0, count = 0, address = 0;
};
std::vector<DirectRun> g_direct_pending;   // handed out since the last draw; read at the next
float g_direct[2][256][4];
bool g_direct_valid[2][256];
uint32_t g_direct_live[2] = {0, 0};        // how many registers of each stage are laid over
uint64_t g_direct_epoch[2] = {0, 0};       // moves on whenever a stage's directly written values change
thread_local DirectRun t_direct;           // the arguments, kept from before the call for after it

void ForgetDirect(uint32_t stage, uint32_t start, uint32_t count) {
    if (g_direct_live[stage] == 0) return;
    for (uint32_t r = start; r < start + count && r < 256; ++r) {
        if (g_direct_valid[stage][r]) {
            g_direct_valid[stage][r] = false;
            g_direct_live[stage] -= 1;
            g_direct_epoch[stage] += 1;
        }
    }
}

// Read the runs the game has filled in since the last draw.
void TakeDirectRuns(const uint8_t* base) {
    for (const DirectRun& run : g_direct_pending) {
        const uint32_t stage = run.pixel != 0 ? 1u : 0u;
        if (run.start >= 256 || run.count == 0) continue;
        const uint32_t count = std::min(run.count, 256u - run.start);
        const uint8_t* p = rl_guest_mem::Resolve(base, run.address, count * 16);
        if (p == nullptr) continue;
        g_direct_epoch[stage] += 1;
        for (uint32_t i = 0; i < count; ++i) {
            for (uint32_t k = 0; k < 4; ++k) g_direct[stage][run.start + i][k] = LoadBEFloat(p + 16 * i + 4 * k);
            if (!g_direct_valid[stage][run.start + i]) {
                g_direct_valid[stage][run.start + i] = true;
                g_direct_live[stage] += 1;
            }
        }
    }
    g_direct_pending.clear();
}

// The game's library sends the device structure's constants to the GPU in
// blocks of four registers, one bit of a 64-bit word per block (the first
// block is the top bit), when a draw finds the bit set. A block sent that way
// replaces whatever the game wrote there directly before it, also when the
// values in the device structure have not changed.
void DeviceConstantsSent(uint32_t stage, uint64_t blocks) {
    if (g_direct_live[stage] == 0) return;
    while (blocks != 0) {
        const uint32_t block = static_cast<uint32_t>(std::countl_zero(blocks));
        blocks &= ~(uint64_t(1) << (63 - block));
        ForgetDirect(stage, 4 * block, 4);
    }
}

// The 256 float constants of a stage, in host order, as a constant buffer of
// the frame. Built in ordinary memory (upload memory is slow to read back) and
// copied once; and when they are the same as the last draw's, that buffer is
// used again.
//
// `bytes` is how far the draw's shader reads (a multiple of 64, from the shader
// cache; 4096 when that is not known or the shader picks registers by a
// computed index). Most shaders read fewer than thirty registers, and
// comparing and copying all 256 for every draw was a tenth of the frame thread
// in a race (the profile of 2026-12-22). A shader never reads past its own
// `bytes`, so a buffer that short is enough for it: both APIs give the shader
// the buffer's address, not a size.
struct StageConstants {
    alignas(16) uint8_t bytes[4096];     // what the buffer in `span` holds, up to span_bytes
    alignas(16) uint8_t raw[4096];       // the device's bytes, as last looked at, up to valid_bytes
    alignas(16) uint8_t swapped[4096];   // the same in host order (always the swap of `raw`)
    uint32_t valid_bytes = 0;
    uint32_t span_bytes = 0;
    uint64_t direct_epoch = 0;
    UploadSpan span;
    uint64_t frame = UINT64_MAX;
};
StageConstants g_stage_constants[2];

UploadSpan StageConstantBuffer(const uint8_t* device_constants, uint32_t stage, uint32_t bytes) {
    static const bool whole = std::getenv("RL_PLUME_WHOLE_CONSTANTS") != nullptr ||
                              std::getenv("RL_PLUME_TRACE_VS") != nullptr;
    if (whole || bytes == 0 || bytes > 4096) bytes = 4096;
    // Most draws change neither the device's constants of a stage nor the
    // directly written ones: the same buffer, with no byte swapped.
    StageConstants& kept = g_stage_constants[stage];
    const bool raw_same = kept.valid_bytes >= bytes && std::memcmp(kept.raw, device_constants, bytes) == 0;
    if (raw_same && kept.frame == g_swaps && kept.span && kept.span_bytes >= bytes &&
        kept.direct_epoch == g_direct_epoch[stage]) {
        return kept.span;
    }
    // The device's constants in host order, kept from draw to draw: a draw
    // usually changes a few registers (a matrix), so only the blocks of four
    // registers that differ are swapped again.
    if (!raw_same) {
        for (uint32_t block = 0; block < bytes; block += 64) {
            if (block < kept.valid_bytes && std::memcmp(kept.raw + block, device_constants + block, 64) == 0) continue;
            for (uint32_t i = block; i < block + 64; i += 4) {
                uint32_t v;
                std::memcpy(&v, device_constants + i, 4);
                v = (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
                std::memcpy(kept.swapped + i, &v, 4);
            }
            std::memcpy(kept.raw + block, device_constants + block, 64);
        }
        kept.valid_bytes = std::max(kept.valid_bytes, bytes);
    }
    alignas(16) uint8_t local[4096];
    std::memcpy(local, kept.swapped, bytes);
    if (g_direct_live[stage] != 0) {
        for (uint32_t r = 0; r < bytes / 16; ++r) {
            if (g_direct_valid[stage][r]) std::memcpy(local + 16 * r, g_direct[stage][r], 16);
        }
    }
    kept.direct_epoch = g_direct_epoch[stage];
    if (kept.frame == g_swaps && kept.span && kept.span_bytes >= bytes && std::memcmp(kept.bytes, local, bytes) == 0) {
        // Only these bytes were looked at: the buffer is vouched for that far.
        kept.span_bytes = bytes;
        return kept.span;
    }
    const UploadSpan span = ArenaTake(bytes, 256);
    if (!span) return span;
    std::memcpy(span.cpu, local, bytes);
    std::memcpy(kept.bytes, local, bytes);
    kept.span = span;
    kept.span_bytes = bytes;
    kept.frame = g_swaps;
    return span;
}

// ---------------------------------------------------------------- conversion on helper threads
//
// The largest conversions of a frame (the instanced grass: some 210,000
// vertices the game writes again every frame) are done on helper threads while
// the game's thread goes on with the frame; the frame waits for them before it
// is handed to the GPU. Only for vertices in a buffer the game is not locking
// and does not pass with the draw: those it writes once a frame, before the
// draws that read them. RL_PLUME_ASYNC_CONVERT=0 converts everything at the
// draw, as before; RL_PLUME_CHECK_ASYNC=1 converts both ways and compares.
void ConvertVertices(const uint8_t* stream, uint32_t stream_stride, uint32_t first, uint32_t count,
                     const VertexLayout& layout, uint32_t slot, uint8_t* out);

struct ConvertJob {
    const uint8_t* stream;
    uint32_t stride, first, count;
    const VertexLayout* layout;
    uint32_t slot;
    uint8_t* out;
};
std::mutex g_convert_mutex;
std::condition_variable g_convert_cv, g_convert_idle_cv;
std::deque<ConvertJob> g_convert_jobs;
uint32_t g_convert_running = 0;
bool g_convert_stop = false;
std::vector<std::thread> g_convert_threads;
struct ConvertCheck {
    std::vector<uint8_t> expected;
    const uint8_t* out;
};
std::vector<ConvertCheck> g_convert_checks;
uint64_t g_convert_checked = 0, g_convert_mismatches = 0;

void ConvertWorker() {
    std::unique_lock<std::mutex> lock(g_convert_mutex);
    for (;;) {
        g_convert_cv.wait(lock, [] { return g_convert_stop || !g_convert_jobs.empty(); });
        if (g_convert_stop) return;
        const ConvertJob job = g_convert_jobs.front();
        g_convert_jobs.pop_front();
        ++g_convert_running;
        lock.unlock();
        ConvertVertices(job.stream, job.stride, job.first, job.count, *job.layout, job.slot, job.out);
        lock.lock();
        if (--g_convert_running == 0 && g_convert_jobs.empty()) g_convert_idle_cv.notify_all();
    }
}

bool AsyncConvertOn() {
    static const bool on = [] {
        const char* p = std::getenv("RL_PLUME_ASYNC_CONVERT");
        return p == nullptr || std::atoi(p) != 0;
    }();
    return on;
}

std::vector<ConvertJob> g_convert_collected;   // the game's thread: not handed over yet
uint32_t g_convert_collected_vertices = 0;

void HandOverConversions() {
    if (g_convert_collected.empty()) return;
    std::lock_guard<std::mutex> lock(g_convert_mutex);
    if (g_convert_threads.empty()) {
        const uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 3u, 5u) - 2u;
        for (uint32_t i = 0; i < threads; ++i) g_convert_threads.emplace_back(ConvertWorker);
    }
    g_convert_jobs.insert(g_convert_jobs.end(), g_convert_collected.begin(), g_convert_collected.end());
    g_convert_collected.clear();
    g_convert_collected_vertices = 0;
    g_convert_cv.notify_all();
}

// Hands a conversion to the helpers, in pieces small enough to share out.
void ConvertLater(const uint8_t* stream, uint32_t stride, uint32_t first, uint32_t count, const VertexLayout& layout,
                  uint32_t slot, uint8_t* out) {
    static const bool check = std::getenv("RL_PLUME_CHECK_ASYNC") != nullptr;
    const uint32_t host_stride = layout.host_strides[slot];
    if (check) {
        ConvertCheck c;
        c.expected.resize(size_t(count) * host_stride);
        ConvertVertices(stream, stride, first, count, layout, slot, c.expected.data());
        c.out = out;
        g_convert_checks.push_back(std::move(c));
    }
    // Most of these are a few hundred vertices each, hundreds a frame: they
    // are collected here and handed over some thousands of vertices at a time,
    // so the helpers are not woken for every one.
    constexpr uint32_t kPiece = 8192;
    for (uint32_t done = 0; done < count; done += kPiece) {
        g_convert_collected.push_back(ConvertJob{stream, stride, first + done, std::min(kPiece, count - done), &layout,
                                                 slot, out + size_t(done) * host_stride});
    }
    g_convert_collected_vertices += count;
    if (g_convert_collected_vertices >= 12288) HandOverConversions();
}

// The game's thread, before the frame goes to the GPU: takes what is still
// waiting itself, then waits for the helpers to finish theirs.
void WaitForConversions() {
    HandOverConversions();
    std::unique_lock<std::mutex> lock(g_convert_mutex);
    while (!g_convert_jobs.empty()) {
        const ConvertJob job = g_convert_jobs.front();
        g_convert_jobs.pop_front();
        lock.unlock();
        ConvertVertices(job.stream, job.stride, job.first, job.count, *job.layout, job.slot, job.out);
        lock.lock();
    }
    g_convert_idle_cv.wait(lock, [] { return g_convert_running == 0 && g_convert_jobs.empty(); });
    lock.unlock();
    for (const ConvertCheck& c : g_convert_checks) {
        ++g_convert_checked;
        if (std::memcmp(c.expected.data(), c.out, c.expected.size()) != 0) ++g_convert_mismatches;
    }
    if (!g_convert_checks.empty() && (g_swaps % 300) == 0) {
        REXLOG_WARN("rl_plume: conversions on helper threads checked: {} so far, {} differ from the same done at the draw",
                    g_convert_checked, g_convert_mismatches);
    }
    g_convert_checks.clear();
}

void StopConversions() {
    {
        std::lock_guard<std::mutex> lock(g_convert_mutex);
        g_convert_stop = true;
        g_convert_cv.notify_all();
    }
    for (std::thread& t : g_convert_threads) {
        if (t.joinable()) t.join();
    }
    g_convert_threads.clear();
}

// ---------------------------------------------------------------- draws

// A rectangle list gives three corners of each rectangle; neither host API has
// one. The fourth corner is across the longest side of the triangle (its
// diagonal), and each of its inputs continues the other three's. Writes two
// triangles, six vertices, for every rectangle. `in` holds host vertices.
bool ExpandRectangles(const uint8_t* in, uint32_t count, uint32_t stride, const std::vector<ElementPlan>& plan,
                      uint8_t* out) {
    const ElementPlan* position = nullptr;
    for (const ElementPlan& e : plan) {
        if (e.position && e.float_components >= 2) position = &e;
    }
    if (position == nullptr || stride > 256) return false;
    for (uint32_t r = 0; r + 3 <= count; r += 3) {
        const uint8_t* v[3] = {in + size_t(r) * stride, in + size_t(r + 1) * stride, in + size_t(r + 2) * stride};
        float p[3][2];
        for (uint32_t i = 0; i < 3; ++i) std::memcpy(p[i], v[i] + position->dst_offset, sizeof(p[i]));
        auto dist = [&](uint32_t a, uint32_t b) {
            const float dx = p[a][0] - p[b][0], dy = p[a][1] - p[b][1];
            return dx * dx + dy * dy;
        };
        // `corner` is the vertex the diagonal does not touch.
        const float d01 = dist(0, 1), d02 = dist(0, 2), d12 = dist(1, 2);
        const uint32_t corner = (d12 >= d01 && d12 >= d02) ? 0u : (d02 >= d01 ? 1u : 2u);
        const uint32_t a = (corner + 1) % 3, b = (corner + 2) % 3;
        uint8_t fourth[256];
        std::memcpy(fourth, v[corner], stride);
        for (const ElementPlan& e : plan) {
            for (uint32_t k = 0; k < e.float_components; ++k) {
                float fa, fb, fc;
                std::memcpy(&fa, v[a] + e.dst_offset + 4 * k, 4);
                std::memcpy(&fb, v[b] + e.dst_offset + 4 * k, 4);
                std::memcpy(&fc, v[corner] + e.dst_offset + 4 * k, 4);
                const float f = fa + fb - fc;
                std::memcpy(fourth + e.dst_offset + 4 * k, &f, 4);
            }
        }
        uint8_t* o = out + size_t(r / 3) * 6 * stride;
        const uint8_t* order[6] = {v[corner], v[a], v[b], v[a], fourth, v[b]};
        for (uint32_t i = 0; i < 6; ++i) std::memcpy(o + size_t(i) * stride, order[i], stride);
    }
    return true;
}

// The guest vertices [first, first + count) of one stream, as host vertices.
void ConvertBlock(const uint8_t* stream, uint32_t stream_stride, uint32_t first, uint32_t count,
                  const VertexLayout& layout, uint32_t slot, uint8_t* out);

// `out` is usually upload memory, which is slow to write a few bytes at a time
// here and a few bytes there (one pass an element does that): the vertices are
// made a block at a time in ordinary memory and copied over in one piece.
void ConvertVertices(const uint8_t* stream, uint32_t stream_stride, uint32_t first, uint32_t count,
                     const VertexLayout& layout, uint32_t slot, uint8_t* out) {
    const uint32_t host_stride = layout.host_strides[slot];
    alignas(64) uint8_t block[16384];
    if (host_stride == 0 || host_stride > sizeof(block)) return;
    const uint32_t per_block = uint32_t(sizeof(block)) / host_stride;
    for (uint32_t done = 0; done < count;) {
        const uint32_t n = std::min(per_block, count - done);
        ConvertBlock(stream, stream_stride, first + done, n, layout, slot, block);
        std::memcpy(out + size_t(done) * host_stride, block, size_t(n) * host_stride);
        done += n;
    }
}

// The same for a layout whose vertices do not each have a record of their own
// (VertexLayout::gathered): vertex n gets record n / divisor, and its number.
void GatherVertices(const uint8_t* stream, uint32_t stream_stride, uint32_t first, uint32_t count,
                    const VertexLayout& layout, uint32_t slot, uint8_t* out) {
    static std::vector<uint8_t> records;   // under g_mutex
    const uint32_t host_stride = layout.host_strides[slot], divisor = layout.divisors[slot];
    const uint32_t first_record = first / divisor, record_count = (first + count - 1) / divisor - first_record + 1;
    records.resize(size_t(record_count) * host_stride);
    ConvertVertices(stream, stream_stride, first_record, record_count, layout, slot, records.data());
    for (uint32_t i = 0; i < count; ++i, out += host_stride) {
        std::memcpy(out, records.data() + size_t((first + i) / divisor - first_record) * host_stride, host_stride);
        if (layout.number_slot == int32_t(slot)) {
            const float number = float(first + i);
            std::memcpy(out + layout.number_offset, &number, sizeof(number));
        }
    }
}

void ConvertBlock(const uint8_t* stream, uint32_t stream_stride, uint32_t first, uint32_t count,
                  const VertexLayout& layout, uint32_t slot, uint8_t* out) {
    const uint32_t host_stride = layout.host_strides[slot];
    for (const ElementPlan& e : layout.plan) {
        if (e.slot != slot) continue;
        const uint8_t* src = stream + size_t(first) * stream_stride + e.src_offset;
        uint8_t* dst = out + e.dst_offset;
        if (e.kind == kFeedCopy && e.endian == 2 && (e.src_bytes & 3) == 0) {
            // The common case: whole dwords, each swapped.
            const uint32_t words = e.src_bytes / 4;
            for (uint32_t v = 0; v < count; ++v, src += stream_stride, dst += host_stride) {
                for (uint32_t w = 0; w < words; ++w) {
                    uint32_t x;
                    std::memcpy(&x, src + 4 * w, 4);
                    x = (x >> 24) | ((x >> 8) & 0x0000FF00u) | ((x << 8) & 0x00FF0000u) | (x << 24);
                    std::memcpy(dst + 4 * w, &x, 4);
                }
            }
            continue;
        }
        if (e.kind == kFeedCopy && e.endian == 1 && (e.src_bytes & 1) == 0) {
            // Whole 16-bit words, each swapped (half floats, 16-bit texture coordinates).
            const uint32_t words = e.src_bytes / 2;
            for (uint32_t v = 0; v < count; ++v, src += stream_stride, dst += host_stride) {
                for (uint32_t w = 0; w < words; ++w) {
                    dst[2 * w] = src[2 * w + 1];
                    dst[2 * w + 1] = src[2 * w];
                }
            }
            continue;
        }
        if (e.kind == kFeedCopy && e.endian == 0) {
            for (uint32_t v = 0; v < count; ++v, src += stream_stride, dst += host_stride) {
                std::memcpy(dst, src, e.src_bytes);
            }
            continue;
        }
        if (e.kind != kFeedCopy && e.type == 0x001A235Au && (e.endian == 1 || e.endian == 2)) {
            // Four signed 16-bit numbers as they are (the instanced grass, a
            // few hundred thousand vertices a frame). Stored with the bytes of
            // each word swapped, or of each dword, which also swaps the pair.
            const uint32_t o = e.endian == 2 ? 2u : 0u;
            for (uint32_t v = 0; v < count; ++v, src += stream_stride, dst += host_stride) {
                const float f[4] = {float(int16_t(uint16_t((uint16_t(src[o]) << 8) | src[o + 1]))),
                                    float(int16_t(uint16_t((uint16_t(src[2 - o]) << 8) | src[3 - o]))),
                                    float(int16_t(uint16_t((uint16_t(src[4 + o]) << 8) | src[5 + o]))),
                                    float(int16_t(uint16_t((uint16_t(src[6 - o]) << 8) | src[7 - o])))};
                std::memcpy(dst, f, 16);
            }
            continue;
        }
        if (e.kind != kFeedCopy && e.type == 0x001A2286u && e.endian == 2) {
            // Four unsigned bytes as they are (bone indices), stored as a swapped dword.
            for (uint32_t v = 0; v < count; ++v, src += stream_stride, dst += host_stride) {
                const float f[4] = {float(src[3]), float(src[2]), float(src[1]), float(src[0])};
                std::memcpy(dst, f, 16);
            }
            continue;
        }
        for (uint32_t v = 0; v < count; ++v, src += stream_stride, dst += host_stride) {
            uint8_t tmp[16];
            std::memcpy(tmp, src, e.src_bytes);
            ApplyEndianSwap(tmp, e.src_bytes, e.endian);
            if (e.kind == kFeedCopy) {
                std::memcpy(dst, tmp, e.src_bytes);
            } else {
                float f[4];
                ElementToFloats(tmp, e.type, f);
                std::memcpy(dst, f, 16);
            }
        }
    }
}

// ---------------------------------------------------------------- kept vertex and index buffers

// Host memory for a physical address, asked of the memory system once a frame
// for each buffer (the check is not free and a race asks several thousand times).
std::unordered_map<uint64_t, const uint8_t*> g_physical_this_frame;
const uint8_t* PhysicalMemoryThisFrame(const uint8_t* base, uint32_t phys, uint32_t size) {
    const uint64_t key = (uint64_t(phys) << 32) | size;
    auto it = g_physical_this_frame.find(key);
    if (it != g_physical_this_frame.end()) return it->second;
    const uint8_t* p = PhysicalMemory(base, phys, size);
    g_physical_this_frame[key] = p;
    return p;
}

// The vertex buffers the game locks, by the physical address of their data and
// with the frame of the last lock: those are being rewritten, and are not kept.
struct LockedBuffer {
    uint32_t size = 0;
    uint64_t frame = 0;
};
std::map<uint32_t, LockedBuffer> g_locked_buffers;
constexpr uint64_t kRewrittenFrames = 90;   // how long after a lock a buffer counts as being rewritten
uint64_t g_lock_count = 0;                  // the vertex buffer locks seen so far

// D3DVertexBuffer_Lock(buffer, ...). The buffer object: the common resource
// header, then its vertex fetch constant (address, size in dwords).
void NoteVertexBufferLock(uint32_t buffer_ea, const uint8_t* base) {
    const uint8_t* object = rl_guest_mem::Resolve(base, buffer_ea, 0x20);
    if (object == nullptr) return;
    const uint32_t va = LoadBE32(object + 0x18) & ~3u;
    const uint32_t phys = va >= 0xE0000000u ? (va & 0x1FFFFFFFu) + 0x1000u : (va & 0x1FFFFFFFu);
    LockedBuffer& locked = g_locked_buffers[phys];
    // A buffer that was locked lately already counts as being rewritten: only a
    // lock that changes that makes the remembered answers stale.
    const uint32_t size = ((LoadBE32(object + 0x1C) >> 2) & 0xFFFFFFu) * 4;
    if (locked.frame == 0 || g_swaps - locked.frame >= kRewrittenFrames || locked.size != size) ++g_lock_count;
    locked.size = size;
    locked.frame = g_swaps;
}

bool RewrittenLately(uint32_t phys, uint32_t size) {
    auto it = g_locked_buffers.upper_bound(phys + (size != 0 ? size - 1 : 0));
    // A stream begins at its buffer or, with an offset, inside it: look at the
    // few buffers that start at or below its end.
    for (uint32_t steps = 0; steps < 4 && it != g_locked_buffers.begin(); ++steps) {
        --it;
        if (it->first + it->second.size > phys && g_swaps - it->second.frame < kRewrittenFrames) return true;
    }
    return false;
}


struct KeptBuffer {
    std::unique_ptr<plume::RenderBuffer> buffer;
    uint64_t bytes = 0;
    uint64_t used_frame = 0;
    uint64_t probe = 0;
    uint64_t checked_frame = UINT64_MAX;
    uint64_t changed_frame = 0;
    bool changes = false;   // seen to change without a lock: not kept until MayKeep has seen it at rest
    uint32_t same_probes = 0;   // equal probes in a row, one a picture, since that wait was over
};
std::unordered_map<uint64_t, KeptBuffer> g_kept_streams, g_kept_indices;
uint64_t g_kept_bytes = 0;

// Whether a buffer's data may be kept (or stay so). `probe` is of its bytes now; asked
// at most once a picture for each buffer. One that was seen to change is left alone for
// a wait and then only probed: it is converted whole again when kSameProbes probes in
// a row were equal, and a change before that starts the wait anew. Converting it as soon
// as the wait was over made a stutter every 361 pictures, 12 seconds of a race: a
// buffer the game rewrites all the time (in a race mainly one of 21 MB) was converted
// whole, seen to change in the next picture, and let go for another 360.
constexpr uint64_t kChangedWait = 4 * kRewrittenFrames;
constexpr uint32_t kSameProbes = 4;
bool MayKeep(KeptBuffer& kept, uint64_t probe) {
    if (kept.buffer != nullptr && probe != kept.probe) {
        g_kept_bytes -= kept.bytes;
        g_retired_buffers[g_slot].push_back(std::move(kept.buffer));
        kept.changes = true;
        kept.changed_frame = g_swaps;
        kept.same_probes = 0;
        return false;
    }
    if (kept.changes) {
        if (kept.same_probes != 0 && probe != kept.probe) {
            kept.changed_frame = g_swaps;
            kept.same_probes = 0;
            return false;
        }
        ++kept.same_probes;
    }
    kept.probe = probe;
    return !kept.changes || kept.same_probes >= kSameProbes;
}
// Since the last report: draws that used kept buffers, draws that converted
// their own vertices, and how many vertices those were and how long it took.
uint64_t g_stat_kept_draws = 0, g_stat_converted_draws = 0, g_stat_converted_vertices = 0;
double g_stat_convert_ms = 0.0;
// RL_PLUME_LOG_CONVERTED=1: which buffers the converting draws read, and why
// they were not kept, in each report.
struct ConvertedFrom {
    uint64_t draws = 0, vertices = 0;
    uint32_t size = 0, stride = 0;
    const char* why = "";
};
std::map<uint32_t, ConvertedFrom> g_stat_converted_from;

// A stream converted whole with a layout and kept, or nullptr when it is being
// rewritten (then the draw converts what it names itself). A kept stream is
// checked once a frame by a sample of its bytes, for a game that writes a
// buffer without locking it.
// What GetCachedStream answered for a stream earlier in this frame: most draws
// of a frame name a stream another draw has named already, and the answer
// stands until the frame ends or the game locks a vertex buffer.
struct StreamMemo {
    uint64_t words[3] = {};
    uint64_t frame = UINT64_MAX, lock_count = 0;
    plume::RenderBuffer* buffer = nullptr;
};
StreamMemo g_stream_memo[2048];

plume::RenderBuffer* GetCachedStreamSlow(const uint8_t* data, uint32_t address, uint32_t size, uint32_t stride,
                                         uint32_t phase, const VertexLayout& layout, uint32_t slot, const uint64_t words[3]);

plume::RenderBuffer* GetCachedStream(const uint8_t* data, uint32_t address, uint32_t size, uint32_t stride,
                                     uint32_t phase, const VertexLayout& layout, uint32_t slot) {
    // `phase`: a stream that starts part of a vertex into the buffer.
    const uint64_t words[3] = {(uint64_t(address) << 32) | size, (uint64_t(stride) << 32) | (phase << 8) | slot, layout.id};
    StreamMemo& memo = g_stream_memo[(words[0] ^ (words[0] >> 29) ^ (words[1] * 0x9E3779B97F4A7C15ull >> 40) ^ words[2]) & 2047];
    if (memo.frame == g_swaps && memo.lock_count == g_lock_count && memo.words[0] == words[0] &&
        memo.words[1] == words[1] && memo.words[2] == words[2]) {
        return memo.buffer;
    }
    plume::RenderBuffer* buffer = GetCachedStreamSlow(data, address, size, stride, phase, layout, slot, words);
    memo.words[0] = words[0];
    memo.words[1] = words[1];
    memo.words[2] = words[2];
    memo.frame = g_swaps;
    memo.lock_count = g_lock_count;
    memo.buffer = buffer;
    return buffer;
}

plume::RenderBuffer* GetCachedStreamSlow(const uint8_t* data, uint32_t address, uint32_t size, uint32_t stride,
                                         uint32_t phase, const VertexLayout& layout, uint32_t slot, const uint64_t words[3]) {
    static const bool off = std::getenv("RL_PLUME_NO_KEPT_BUFFERS") != nullptr;   // a test switch
    if (off || size > (64u << 20) || RewrittenLately(address, size)) return nullptr;
    KeptBuffer& kept = g_kept_streams[Fnv(words, 3 * sizeof(uint64_t))];
    if (size <= phase) return nullptr;
    const uint32_t vertices = (size - phase) / stride;
    // Used, kept or not: SweepKeptBuffers would forget that it changes.
    kept.used_frame = g_swaps;
    if (kept.changes && g_swaps - kept.changed_frame < kChangedWait) return nullptr;
    if (kept.checked_frame != g_swaps) {
        kept.checked_frame = g_swaps;
        if (!MayKeep(kept, Probe(data, size))) return nullptr;
    } else if (kept.changes && kept.same_probes < kSameProbes) {
        return nullptr;   // probed by another draw of this picture: not at rest yet
    }
    if (kept.buffer == nullptr) {
        const uint64_t bytes = uint64_t(vertices) * layout.host_strides[slot];
        if (vertices == 0) return nullptr;
        plume::RenderBufferFlags flags = plume::RenderBufferFlag::VERTEX;
        kept.buffer = g_device->createBuffer(plume::RenderBufferDesc::UploadBuffer(bytes, flags));
        auto* out = kept.buffer != nullptr ? static_cast<uint8_t*>(kept.buffer->map()) : nullptr;
        if (out == nullptr) {
            kept.buffer.reset();
            return nullptr;
        }
        ConvertVertices(data + phase, stride, 0, vertices, layout, slot, out);
        kept.buffer->unmap();
        kept.changes = false;
        kept.bytes = bytes;
        g_kept_bytes += bytes;
    }
    return kept.buffer.get();
}

// The same for an index buffer: its indices in host order, whole.
plume::RenderBuffer* GetCachedIndices(const uint8_t* base, uint32_t address, uint32_t size, bool index32) {
    static const bool off = std::getenv("RL_PLUME_NO_KEPT_BUFFERS") != nullptr;
    if (off || size == 0 || size > (64u << 20)) return nullptr;
    const uint64_t words[2] = {(uint64_t(address) << 32) | size, index32 ? 1u : 0u};
    KeptBuffer& kept = g_kept_indices[Fnv(words, sizeof(words))];
    kept.used_frame = g_swaps;
    if (kept.changes && g_swaps - kept.changed_frame < kChangedWait) return nullptr;
    if (kept.checked_frame == g_swaps) {
        if (kept.buffer != nullptr) return kept.buffer.get();
        if (kept.changes && kept.same_probes < kSameProbes) return nullptr;
    }
    const uint8_t* data = rl_guest_mem::Resolve(base, address, size);
    if (data == nullptr) return nullptr;
    if (kept.checked_frame != g_swaps) {
        kept.checked_frame = g_swaps;
        if (!MayKeep(kept, Probe(data, size))) return nullptr;
    }
    if (kept.buffer == nullptr) {
        kept.buffer = g_device->createBuffer(plume::RenderBufferDesc::UploadBuffer(size, plume::RenderBufferFlag::INDEX));
        auto* out = kept.buffer != nullptr ? static_cast<uint8_t*>(kept.buffer->map()) : nullptr;
        if (out == nullptr) {
            kept.buffer.reset();
            return nullptr;
        }
        if (index32) {
            for (uint32_t i = 0; i + 4 <= size; i += 4) {
                const uint32_t v = LoadBE32(data + i);
                std::memcpy(out + i, &v, 4);
            }
        } else {
            for (uint32_t i = 0; i + 2 <= size; i += 2) {
                const uint16_t v = LoadBE16(data + i);
                std::memcpy(out + i, &v, 2);
            }
        }
        kept.buffer->unmap();
        kept.changes = false;
        kept.bytes = size;
        g_kept_bytes += size;
    }
    return kept.buffer.get();
}

// Textures read from guest memory that nothing has sampled for a while are
// let go, and their heap slots with them: the game loads and frees textures as
// it moves between screens and stages, and each address, size and format is an
// entry of its own.
void SweepTextures() {
    constexpr uint64_t kUnusedFrames = 900;
    for (auto it = g_texture_cache.begin(); it != g_texture_cache.end();) {
        CachedTexture& entry = it->second;
        if (entry.texture != nullptr && entry.seen_frame != UINT64_MAX && g_swaps - entry.seen_frame > kUnusedFrames) {
            g_texture_bytes -= entry.bytes;
            g_retired[g_slot].push_back(std::move(entry.texture));
            ReleaseTextureSlot(entry.slot);
            it = g_texture_cache.erase(it);
        } else {
            ++it;
        }
    }
}

// Kept buffers no draw has named for a while are let go: the game frees
// and reallocates its buffers (a new stage, a new car), and each address, size
// and layout is an entry of its own.
void SweepKeptBuffers() {
    constexpr uint64_t kUnusedFrames = 600;
    for (auto* map : {&g_kept_streams, &g_kept_indices}) {
        for (auto it = map->begin(); it != map->end();) {
            if (g_swaps - it->second.used_frame > kUnusedFrames) {
                if (it->second.buffer != nullptr) {
                    g_kept_bytes -= it->second.bytes;
                    g_retired_buffers[g_slot].push_back(std::move(it->second.buffer));
                }
                it = map->erase(it);
            } else {
                ++it;
            }
        }
    }
}

// ---------------------------------------------------------------- how bright the picture is
//
// The game measures its picture (rl_brightness.cpp): in each view of each picture it draws
// one of eight ranges of brightness with the shader below, which keeps the pixels in the
// range, and an occlusion query round the draw counts them. The GPU plugin sees no pixels
// and answers every query with 1000. The true number is counted here, on the processor:
// the picture the draw reads is copied small (never larger than the game's own size of it,
// so that it costs the same at every internal resolution), and read when the frame has run.

constexpr uint64_t kBrightnessShader = 0x8dc8d508971082abull;
// The size of the small copy: the game's own of the picture it measures. Its rows are a
// multiple of 256 bytes and the whole a multiple of 512, as D3D12 wants them in a buffer.
constexpr uint32_t kBrightnessW = 320, kBrightnessH = 180;
constexpr uint64_t kBrightnessBytes = uint64_t(kBrightnessW) * 4 * kBrightnessH;
constexpr uint32_t kBrightnessViews = 4;   // draws of this kind in one picture: one a view
constexpr uint32_t kQueries = 512;         // the game's own limit

struct QueryCount {
    QueryAnswer answer = QueryAnswer::kNotCounted;
    uint32_t pixels = 0;
};
QueryCount g_query_counts[kQueries];
uint32_t g_query_begun = kQueries;                      // the one begun last; kQueries = none
float g_query_region[4] = {0.0f, 0.0f, 1.0f, 1.0f};     // and the part of the picture its view covers

struct BrightnessCount {
    uint32_t query = 0;
    uint32_t width = 0, height = 0;   // of the part of the small copy that was drawn
    float from = 0.0f, range = 0.0f;  // the brightnesses that count, from the draw's constants
    float pixels = 0.0f;              // how many pixels the game's draw covers
};
struct BrightnessFrame {
    std::unique_ptr<plume::RenderBuffer> buffer;   // room for kBrightnessViews copies, kept
    BrightnessCount counts[kBrightnessViews];
    uint32_t count = 0;
};
BrightnessFrame g_brightness_frames[2];   // by frame slot
HostImage g_brightness_picture;           // the small copy, kept

// RL_PLUME_NO_BRIGHTNESS_COUNT=1: every query is answered 1000, as before the count.
bool CountsBrightness() {
    static const bool off = std::getenv("RL_PLUME_NO_BRIGHTNESS_COUNT") != nullptr;
    return !off && Enabled();
}

bool LogsBrightness() {
    static const bool on = std::getenv("RL_PLUME_LOG_BRIGHTNESS") != nullptr;
    return on;
}

// Said once for each reason (a literal, known by its address): what keeps failing does so at
// every picture, and its text is made for the first one only.
template <typename... Args>
void NoBrightnessCount(fmt::format_string<Args...> why, Args&&... args) {
    static std::set<const char*> said;
    if (said.insert(fmt::string_view(why).data()).second) {
        REXLOG_WARN("rl_plume: the picture's brightness could not be counted ({}): 1000 pixels is answered instead",
                    fmt::format(why, std::forward<Args>(args)...));
    }
}

// A draw with the brightness shader is about to be recorded; `t` is the picture it reads.
// Before the draw's targets are set: this sets others.
void RecordBrightness(const DecodedTexture& t, const plume::RenderViewport& viewport) {
    if (!CountsBrightness()) return;
    const uint32_t query = std::exchange(g_query_begun, kQueries);
    if (query >= kQueries) return NoBrightnessCount("a draw without a query");
    BrightnessFrame& frame = g_brightness_frames[g_slot];
    if (frame.count >= kBrightnessViews) return NoBrightnessCount("more views than there is room for");
    const auto it = g_resolved.find(t.base_address);
    if (!t.valid || it == g_resolved.end() || it->second.texture == nullptr) {
        return NoBrightnessCount("a {}x{} texture of format {} that no resolve made", t.width, t.height, t.format);
    }
    HostImage& picture = it->second;
    // Whatever format the colours are held in, the copy is 8 bits each, as the console's is.
    using F = plume::RenderFormat;
    if (picture.format != F::B8G8R8A8_UNORM && picture.format != F::R16G16B16A16_UNORM && picture.format != F::R16G16B16A16_FLOAT) {
        return NoBrightnessCount("a picture of format {}", uint32_t(picture.format));
    }
    const float x = g_query_region[0], y = g_query_region[1], w = g_query_region[2], h = g_query_region[3];
    if (!(x >= 0.0f && y >= 0.0f && w > 0.0f && h > 0.0f && x + w <= 1.001f && y + h <= 1.001f)) {
        return NoBrightnessCount("a view at {:g},{:g} of {:g}x{:g}", x, y, w, h);
    }
    if (frame.buffer == nullptr) {
        frame.buffer = g_device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(kBrightnessBytes * kBrightnessViews));
    }
    if (g_brightness_picture.texture == nullptr) {
        g_brightness_picture.texture =
            g_device->createTexture(plume::RenderTextureDesc::ColorTarget(kBrightnessW, kBrightnessH, kColorFormat));
        g_brightness_picture.format = kColorFormat;
    }
    if (frame.buffer == nullptr || g_brightness_picture.texture == nullptr) return NoBrightnessCount("no memory for the copy");

    // Only this view's part of the picture, at the game's own size of it.
    BrightnessCount c;
    c.query = query;
    c.width = std::clamp(uint32_t(std::lround(float(picture.width) * w)), 1u, kBrightnessW);
    c.height = std::clamp(uint32_t(std::lround(float(picture.height) * h)), 1u, kBrightnessH);
    const float* constants = reinterpret_cast<const float*>(g_stage_constants[1].bytes);
    c.from = constants[0];
    c.range = constants[1];
    c.pixels = viewport.width * w * viewport.height * h;
    Transition(g_brightness_picture, plume::RenderTextureLayout::COLOR_WRITE);
    const plume::RenderFramebuffer* fb = FramebufferFor(g_brightness_picture.texture.get(), nullptr);
    if (std::exchange(g_brightness_picture.fresh, false)) {
        // D3D12 wants a new target cleared before the first draw into it.
        g_cmd->setFramebuffer(fb);
        g_cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
        g_bound_fb = nullptr;
        g_fb_dirty = true;
    }
    const float part[4] = {x, y, w, h};
    if (!Blit(picture, fb, kColorFormat,
              plume::RenderViewport(0.0f, 0.0f, float(c.width), float(c.height)), part, 1.0f, true)) {
        return NoBrightnessCount("the copy could not be drawn");
    }
    Transition(g_brightness_picture, plume::RenderTextureLayout::COPY_SOURCE);
    g_cmd->copyTextureRegion(
        plume::RenderTextureCopyLocation::PlacedFootprint(frame.buffer.get(), kColorFormat, kBrightnessW, kBrightnessH, 1,
                                                          kBrightnessW, kBrightnessBytes * frame.count),
        plume::RenderTextureCopyLocation::Subresource(g_brightness_picture.texture.get()));
    g_fb_dirty = true;
    frame.counts[frame.count++] = c;
    g_query_counts[query] = {QueryAnswer::kNotYet, 0};
    static bool said = false;
    if (!std::exchange(said, true)) {
        REXLOG_WARN("rl_plume: the game's brightness measurement gets the true count of pixels");
    }
}

// The frame recorded in this slot has run: count what it copied. A query that was begun
// again in the meantime is not waiting for this count any more.
void ReadBrightness(uint32_t slot) {
    BrightnessFrame& frame = g_brightness_frames[slot];
    if (frame.count == 0) return;
    const auto start = std::chrono::steady_clock::now();
    const auto* copies = static_cast<const uint8_t*>(frame.buffer->map());
    if (copies == nullptr) NoBrightnessCount("the copy could not be read");
    for (uint32_t i = 0; i < frame.count; ++i) {
        const BrightnessCount& c = frame.counts[i];
        QueryCount& query = g_query_counts[c.query];
        if (copies == nullptr) {
            query = QueryCount();
            continue;
        }
        uint32_t inside = 0;
        for (uint32_t y = 0; y < c.height; ++y) {
            const uint8_t* row = copies + kBrightnessBytes * i + size_t(y) * kBrightnessW * 4;
            for (uint32_t x = 0; x < c.width; ++x) {
                // The shader's own weights and test; the bytes are blue, green, red, alpha.
                const float above =
                    (row[4 * x + 2] * 0.299f + row[4 * x + 1] * 0.587f + row[4 * x] * 0.114f) / 255.0f - c.from;
                inside += uint32_t(above >= 0.0f) & uint32_t(c.range - above >= 0.0f);
            }
        }
        const float share = float(inside) / float(c.width * c.height);
        if (query.answer == QueryAnswer::kNotYet) query = {QueryAnswer::kCounted, uint32_t(std::lround(share * c.pixels))};
        if (LogsBrightness() && g_swaps % 300 < 24) {
            REXLOG_WARN("rl_plume: picture {}: query {}: brightness {:g} to {:g}: {} of {:g} pixels, from {}x{}", g_swaps,
                        c.query, c.from, c.from + c.range, query.pixels, c.pixels, c.width, c.height);
        }
    }
    if (copies != nullptr) frame.buffer->unmap();
    frame.count = 0;
    if (LogsBrightness()) {
        static double ms = 0.0;
        static uint32_t frames = 0;
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (++frames == 600) {
            REXLOG_WARN("rl_plume: counting the brightness took {:.3f} ms a picture", ms / frames);
            ms = 0.0;
            frames = 0;
        }
    }
}

// What a draw call asks for, whichever of the three functions it came through.
struct DrawCall {
    uint32_t primitive = 0;
    bool indexed = false;
    uint32_t first_vertex = 0, vertex_count = 0;   // not indexed
    int32_t base_vertex = 0;                       // indexed
    uint32_t start_index = 0, index_count = 0;
    uint32_t up_data = 0, up_stride = 0;           // DrawVerticesUP: stream 0 is this memory
};

Outcome Draw(const PPCContext& ctx, const uint8_t* base, const DrawCall& call) {
    // RL_PLUME_SKIP_INDEXED=1: a test switch, to see how fast the game runs when
    // the renderer does next to nothing (a race still holds 30 frames a second:
    // the game asks for that itself).
    static const bool skip_indexed = std::getenv("RL_PLUME_SKIP_INDEXED") != nullptr;
    if (skip_indexed && call.indexed) return kDrawn;
    ScopedTime whole(kTimeDraw);
    std::optional<ScopedTime> part(std::in_place, kTimeLookup);
    const uint32_t primitive = call.primitive;
    // 4 triangle list, 5 triangle fan, 6 triangle strip, 8 rectangle list, 13 quad list.
    if (primitive != 4 && primitive != 5 && primitive != 6 && primitive != 8 && primitive != 13) {
        SayOnce(fmt::format("primitive type {}", primitive));
        return kTopology;
    }
    // Fans, rectangles and quads have no host form and become triangle lists.
    const bool rebuilt = primitive == 5 || primitive == 8 || primitive == 13;
    if (rebuilt && call.indexed) {
        SayOnce(fmt::format("an indexed draw of primitive type {}", primitive));
        return kTopology;
    }
    const uint32_t ask_count = call.indexed ? call.index_count : call.vertex_count;
    if (ask_count == 0 || ask_count > (1u << 22)) return kVertexLayout;
    const uint8_t* device = rl_guest_mem::Resolve(base, ctx.r3.u32, 13000);
    if (device == nullptr) return kNoMemory;

    const uint32_t vs_object = LoadBE32(device + dev::kVs), ps_object = LoadBE32(device + dev::kPs);
    // The hash of each shader object, asked for once a frame (the look-up takes a lock).
    auto hash_of = [](uint32_t object) {
        struct Memo {
            uint32_t object = 0;
            uint64_t frame = UINT64_MAX, hash = 0;
        };
        static Memo memos[128];
        Memo& memo = memos[(object >> 4) & 127u];
        if (memo.frame != g_swaps || memo.object != object) {
            memo.object = object;
            memo.frame = g_swaps;
            memo.hash = rl_d3d9_trace::ShaderHashOfObject(object);
        }
        return memo.hash;
    };
    const uint64_t vs_hash = hash_of(vs_object);
    const uint64_t ps_hash = hash_of(ps_object);
    if (vs_hash == 0 || ps_hash == 0) return kNoShaderObject;
    const ShaderRecord* vs_rec = FindShaderRecord(vs_hash);
    const ShaderRecord* ps_rec = FindShaderRecord(ps_hash);
    if (vs_rec == nullptr || ps_rec == nullptr) {
        SayOnce(fmt::format("shader {:016x} is not in rally_shaders.bin and could not be made",
                            vs_rec == nullptr ? vs_hash : ps_hash));
        return kNoTranslatedShader;
    }
    auto decl_it = g_decls.find(LoadBE32(device + dev::kDecl));
    if (decl_it == g_decls.end()) return kNoDeclaration;
    const VertexLayout& layout = GetLayout(*vs_rec, decl_it->second);
    if (!layout.ok) return kVertexLayout;
    if (rebuilt && layout.streams.size() != 1) {
        SayOnce("a fan, rectangle or quad list from more than one stream");
        return kVertexLayout;
    }
    if (primitive == 8 && layout.gathered) {
        // A rectangle's fourth corner is made up here: it has no number.
        SayOnce(fmt::format("a rectangle list with vertex shader {:016x}, which works from the vertex number", vs_hash));
        return kVertexLayout;
    }

    if (!InitLocked() || !EnsureResources()) return kNoMemory;
    part.emplace(kTimeTargets);
    DrawTargets targets;
    if (!FindTargets(device, base, targets)) return kNoTarget;
    part.emplace(kTimeLookup);

    // RB_COLORCONTROL: the alpha test's comparison in bits 0-2, its enable in
    // bit 3. The translated shaders have one form of the test, "greater".
    const uint32_t color_control = LoadBE32(device + dev::kColorControl);
    bool alpha_test = (color_control & 0x8) != 0 && (color_control & 0x7) != 7;
    if (alpha_test && (color_control & 0x7) != 4 && (color_control & 0x7) != 6) {
        SayOnce(fmt::format("alpha test comparison {}", color_control & 0x7));
    }
    // Bit 4: alpha to mask. On the console a pixel's alpha picks how many of
    // its samples are written (chain-link fences, nets), with no alpha test
    // set. With one sample a pixel here, that is a cut at one half; without it
    // the gaps of a fence would be written as solid as its wires.
    const bool alpha_to_mask = !alpha_test && (color_control & 0x10) != 0;
    // (With antialiasing the alpha does pick the samples.)
    const bool alpha_to_coverage = alpha_to_mask && targets.color->samples > 1;
    if (alpha_to_mask && !alpha_to_coverage) alpha_test = true;

    PipelineKey key;
    std::memset(&key, 0, sizeof(key));
    key.vs = vs_hash;
    key.ps = ps_hash;
    key.decl = decl_it->second.content_hash;
    key.vs_spec = layout.vs_spec;
    key.ps_spec = alpha_test ? kSpecAlphaTest : 0u;
    key.strip = primitive == 6 ? 1u : 0u;
    key.blend = LoadBE32(device + dev::kBlendControl0);
    key.depth = targets.depth != nullptr ? LoadBE32(device + dev::kDepthControl) : 0u;
    if ((key.depth & 1u) != 0) {
        key.stencil = LoadBE32(device + dev::kStencilRefMask) & 0x00FFFFFFu;
        NoteStencilWrites(targets.depth->stencil_values, key.depth, key.stencil);
    }
    key.mask = LoadBE32(device + dev::kColorMask) & 0xF;
    key.color_format = static_cast<uint32_t>(targets.color->format);
    key.has_depth = targets.depth != nullptr ? 1u : 0u;
    key.samples = targets.color->samples;
    key.alpha_to_coverage = alpha_to_coverage ? 1u : 0u;
    // Culling, except for the primitives rebuilt as triangles here (their
    // winding is this code's, not the game's) and with RL_PLUME_NO_CULL=1.
    static const bool no_cull = std::getenv("RL_PLUME_NO_CULL") != nullptr;
    key.cull = (rebuilt || no_cull) ? 0u : (LoadBE32(device + dev::kModeCntl) & 7u);
    plume::RenderPipeline* pipeline = GetPipeline(key, *vs_rec, *ps_rec, layout);
    if (pipeline == nullptr) return kPipelineFailed;

    if (!OpenFrame()) return kNoMemory;

    const Hud2DKind hud2d = Hud2DKindOf(vs_hash, targets.color->width, call.up_data != 0);
    int hud_side = 0;   // a piece of the race HUD that went to an edge of the picture (rl_hud.cpp)

    // Where each stream's vertices are in guest memory.
    part.emplace(kTimeVertices);
    struct StreamSource {
        const uint8_t* data = nullptr;
        uint32_t stride = 0, size = 0, address = 0;
        // The whole vertex buffer the stream is in, for keeping it converted:
        // its memory, and where in it the stream starts.
        const uint8_t* buffer_data = nullptr;
        uint32_t buffer_address = 0, buffer_size = 0, offset = 0;
    };
    StreamSource sources[8];
    for (uint32_t slot = 0; slot < layout.streams.size(); ++slot) {
        const uint32_t stream = layout.streams[slot];
        StreamSource& src = sources[slot];
        if (call.up_data != 0) {
            if (stream != 0) {
                SayOnce("a DrawVerticesUP whose shader reads a stream other than 0");
                return kVertexLayout;
            }
            src.stride = call.up_stride;
            src.size = call.vertex_count * call.up_stride;
            src.data = rl_guest_mem::Resolve(base, call.up_data, src.size);
        } else {
            // The stream's vertex fetch constant: address (with the stream's
            // offset in it) and size in dwords. Its stride is beside it.
            const uint8_t* fc = device + 1152 + 8 * (95 - stream);
            const uint32_t d0 = LoadBE32(fc), d1 = LoadBE32(fc + 4);
            src.stride = uint32_t(device[dev::kStrideDiv4 + stream]) * 4;
            src.size = ((d1 >> 2) & 0xFFFFFFu) * 4;
            src.address = d0 & 0x1FFFFFFCu;
            if ((d0 & 3) != 3 || src.size == 0) return kNoMemory;
            src.data = PhysicalMemoryThisFrame(base, src.address, src.size);
            // The buffer object set on this stream: the common resource
            // header, then its vertex fetch constant (address, size in dwords).
            if (const uint8_t* object = rl_guest_mem::Resolve(base, LoadBE32(device + dev::kStreams + 4 * stream), 0x20)) {
                const uint32_t va = LoadBE32(object + 0x18) & ~3u;
                const uint32_t buffer = va >= 0xE0000000u ? (va & 0x1FFFFFFFu) + 0x1000u : (va & 0x1FFFFFFFu);
                const uint32_t buffer_size = ((LoadBE32(object + 0x1C) >> 2) & 0xFFFFFFu) * 4;
                if (src.address >= buffer && uint64_t(src.address) + src.size <= uint64_t(buffer) + buffer_size) {
                    src.buffer_address = buffer;
                    src.buffer_size = buffer_size;
                    src.offset = src.address - buffer;
                    src.buffer_data = PhysicalMemoryThisFrame(base, buffer, buffer_size);
                }
            }
        }
        if (src.data == nullptr || src.stride == 0) return kNoMemory;
        for (const ElementPlan& e : layout.plan) {
            if (e.slot == slot && e.src_offset + e.src_bytes > src.stride) return kVertexLayout;
        }
    }
    if (Trace2DNow()) {
        for (const ElementPlan& e : layout.plan) {
            if (e.slot != 0 || !e.position || e.float_components < 2) continue;
            Trace2D(ctx, base, vs_hash, ps_hash, targets.color->width, targets.color->height, call.up_data != 0,
                    sources[0].data, sources[0].stride, sources[0].size, e.src_offset);
        }
    }

    // Streams the game is not rewriting are converted once, whole, and kept
    // (GetCachedStream). When every stream of the draw is one of those, the
    // draw names its vertices in them directly; otherwise the vertices the
    // draw names are converted now, into the frame's own memory.
    plume::RenderBuffer* kept[8] = {};
    bool all_kept = !rebuilt && call.up_data == 0 && !layout.gathered;
    for (uint32_t slot = 0; all_kept && slot < layout.streams.size(); ++slot) {
        const StreamSource& src = sources[slot];
        if (src.buffer_data != nullptr) {
            kept[slot] = GetCachedStream(src.buffer_data, src.buffer_address, src.buffer_size, src.stride,
                                         src.offset % src.stride, layout, slot);
        }
        all_kept = kept[slot] != nullptr;
    }

    // The indices, in host order, and (when vertices are converted now) the
    // range of vertices they name.
    part.emplace(kTimeIndices);
    plume::RenderIndexBufferView index_view;
    uint32_t host_start_index = 0;
    bool index32 = false;
    uint32_t first_vertex = call.first_vertex, vertex_count = call.vertex_count;
    int32_t host_base_vertex = 0;
    if (call.indexed) {
        // A D3DIndexBuffer: the common resource header, then its address and
        // size. Bit 31 of the first word says 32-bit indices.
        const uint8_t* object = rl_guest_mem::Resolve(base, LoadBE32(device + dev::kIndices), 0x20);
        if (object == nullptr) return kNoMemory;
        index32 = (LoadBE32(object) & 0x80000000u) != 0;
        const uint32_t index_bytes = index32 ? 4u : 2u;
        const plume::RenderFormat index_format = index32 ? plume::RenderFormat::R32_UINT : plume::RenderFormat::R16_UINT;
        const uint32_t address = LoadBE32(object + 0x18), size = LoadBE32(object + 0x1C);
        if ((uint64_t(call.start_index) + call.index_count) * index_bytes > size) return kNoMemory;
        plume::RenderBuffer* kept_indices = all_kept ? GetCachedIndices(base, address, size, index32) : nullptr;
        if (kept_indices != nullptr) {
            index_view = plume::RenderIndexBufferView(kept_indices->at(0), size, index_format);
            host_start_index = call.start_index;
            host_base_vertex = call.base_vertex;
        } else {
            const uint8_t* src = rl_guest_mem::Resolve(base, address + call.start_index * index_bytes,
                                                       call.index_count * index_bytes);
            if (src == nullptr) return kNoMemory;
            const UploadSpan ib = ArenaTake(uint64_t(call.index_count) * index_bytes, 4);
            if (!ib) return kNoMemory;
            uint32_t lo = UINT32_MAX, hi = 0;
            if (index32) {
                auto* dst = reinterpret_cast<uint32_t*>(ib.cpu);
                for (uint32_t i = 0; i < call.index_count; ++i) {
                    const uint32_t v = LoadBE32(src + 4 * i);
                    dst[i] = v;
                    if (v == 0xFFFFFFFFu) continue;   // a strip's restart
                    lo = std::min(lo, v);
                    hi = std::max(hi, v);
                }
            } else {
                auto* dst = reinterpret_cast<uint16_t*>(ib.cpu);
                for (uint32_t i = 0; i < call.index_count; ++i) {
                    const uint16_t v = LoadBE16(src + 2 * i);
                    dst[i] = v;
                    if (v == 0xFFFFu && primitive == 6) continue;
                    lo = std::min<uint32_t>(lo, v);
                    hi = std::max<uint32_t>(hi, v);
                }
            }
            if (lo > hi) return kVertexLayout;
            index_view = plume::RenderIndexBufferView(ib.buffer->at(ib.offset), call.index_count * index_bytes, index_format);
            if (all_kept) {
                host_base_vertex = call.base_vertex;
            } else {
                const int64_t first = int64_t(call.base_vertex) + lo;
                if (first < 0) return kVertexLayout;
                first_vertex = uint32_t(first);
                vertex_count = hi - lo + 1;
                host_base_vertex = -int32_t(lo);
            }
        }
    }

    // The vertices of each stream, as host vertices.
    part.emplace(kTimeVertices);
    uint32_t host_count = vertex_count;
    uint32_t host_first_vertex = 0;
    plume::RenderVertexBufferView views[8];
    if (all_kept) {
        // A kept buffer starts at the guest buffer's start; the stream at its offset.
        for (uint32_t slot = 0; slot < layout.streams.size(); ++slot) {
            const StreamSource& src = sources[slot];
            const uint32_t vertices = (src.buffer_size - src.offset % src.stride) / src.stride;
            const uint32_t skip = src.offset / src.stride;
            views[slot] = plume::RenderVertexBufferView(kept[slot]->at(uint64_t(skip) * layout.host_strides[slot]),
                                                        (vertices - skip) * layout.host_strides[slot]);
        }
        host_first_vertex = call.first_vertex;
        ++g_stat_kept_draws;
        if (!call.indexed) {
            for (uint32_t slot = 0; slot < layout.streams.size(); ++slot) {
                if ((uint64_t(call.first_vertex) + call.vertex_count) * sources[slot].stride > sources[slot].size) {
                    return kNoMemory;
                }
            }
        }
    } else {
        if (vertex_count == 0 || vertex_count > (1u << 22)) return kVertexLayout;
        host_count = primitive == 8    ? (vertex_count / 3) * 6
                     : primitive == 13 ? (vertex_count / 4) * 6
                     : primitive == 5  ? (vertex_count >= 3 ? (vertex_count - 2) * 3 : 0)
                                       : vertex_count;
        if (host_count == 0) return kVertexLayout;
        ++g_stat_converted_draws;
        g_stat_converted_vertices += vertex_count;
        static const bool log_converted = std::getenv("RL_PLUME_LOG_CONVERTED") != nullptr;
        if (log_converted) {
            const StreamSource& src = sources[0];
            ConvertedFrom& from = g_stat_converted_from[src.buffer_data != nullptr ? src.buffer_address : src.address];
            from.draws += 1;
            from.vertices += vertex_count;
            from.size = src.buffer_data != nullptr ? src.buffer_size : src.size;
            from.stride = src.stride;
            from.why = rebuilt                                                ? "a primitive rebuilt as triangles"
                       : call.up_data != 0                                    ? "vertices given with the draw"
                       : src.buffer_data == nullptr                           ? "no buffer object around the stream"
                       : RewrittenLately(src.buffer_address, src.buffer_size) ? "locked lately"
                                                                              : "changed without a lock, or another stream";
        }
        const auto convert_start =
            g_timing_now ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
        static std::vector<uint8_t> scratch;
        // The game's 2D, when the picture is not 16:9 (see Hud2DKindOf): where
        // its position and texture coordinates are in the host vertex.
        int32_t squeeze_position = -1, squeeze_texcoord = -1;
        if (hud2d == k2D || hud2d == k2DLayer) {
            for (const ElementPlan& e : layout.plan) {
                if (e.slot != 0 || e.kind != kFeedCopy || e.endian != 2 || e.float_components < 2) continue;
                if (e.position) squeeze_position = int32_t(e.dst_offset);
                if (e.texcoord0 && hud2d == k2DLayer) squeeze_texcoord = int32_t(e.dst_offset);
            }
            if (hud2d == k2DLayer && squeeze_texcoord < 0) squeeze_position = -1;
        }
        for (uint32_t slot = 0; slot < layout.streams.size(); ++slot) {
            const StreamSource& src = sources[slot];
            const uint32_t host_stride = layout.host_strides[slot];
            const uint64_t last_record = (uint64_t(first_vertex) + vertex_count - 1) / layout.divisors[slot];
            if ((last_record + 1) * src.stride > src.size) {
                SayOnce(fmt::format("a draw that reads past stream {} ({} vertices of {} bytes from {}, {} bytes there)",
                                    layout.streams[slot], vertex_count, src.stride, first_vertex, src.size));
                return kNoMemory;
            }
            const UploadSpan vb = ArenaTake(uint64_t(host_count) * host_stride, 16);
            if (!vb) return kNoMemory;
            if (!rebuilt && !layout.gathered && vertex_count >= 64 && call.up_data == 0 && src.buffer_data != nullptr && AsyncConvertOn() &&
                !RewrittenLately(src.buffer_address, src.buffer_size)) {
                ConvertLater(src.data, src.stride, first_vertex, vertex_count, layout, slot, vb.cpu);
            } else if (!rebuilt && !layout.gathered) {
                ConvertVertices(src.data, src.stride, first_vertex, vertex_count, layout, slot, vb.cpu);
            } else {
                scratch.resize(size_t(vertex_count) * host_stride);
                if (layout.gathered) {
                    GatherVertices(src.data, src.stride, first_vertex, vertex_count, layout, slot, scratch.data());
                } else {
                    ConvertVertices(src.data, src.stride, first_vertex, vertex_count, layout, slot, scratch.data());
                }
                if (!rebuilt) {
                    std::memcpy(vb.cpu, scratch.data(), scratch.size());
                } else if (primitive == 8) {
                    if (!ExpandRectangles(scratch.data(), vertex_count, host_stride, layout.plan, vb.cpu)) {
                        SayOnce("a rectangle list whose position is not two or more floats");
                        return kVertexLayout;
                    }
                } else {
                    // A fan is (0, i, i + 1); a quad is (0, 1, 2) and (0, 2, 3).
                    uint8_t* o = vb.cpu;
                    auto put = [&](uint32_t index) {
                        std::memcpy(o, scratch.data() + size_t(index) * host_stride, host_stride);
                        o += host_stride;
                    };
                    if (primitive == 5) {
                        for (uint32_t i = 1; i + 1 < vertex_count; ++i) { put(0); put(i); put(i + 1); }
                    } else {
                        for (uint32_t q = 0; q + 4 <= vertex_count; q += 4) {
                            put(q); put(q + 1); put(q + 2); put(q); put(q + 2); put(q + 3);
                        }
                    }
                }
            }
            if (slot == 0 && squeeze_position >= 0) {
                hud_side =
                    Squeeze2DVertices(vb.cpu, host_count, host_stride, uint32_t(squeeze_position), squeeze_texcoord);
            }
            views[slot] = plume::RenderVertexBufferView(vb.buffer->at(vb.offset), host_count * host_stride);
        }
        if (g_timing_now) {
            g_stat_convert_ms +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - convert_start).count();
        }
    }

    // The constants: 256 float4 for each stage, and the shared block.
    part.emplace(kTimeConstants);
    TakeDirectRuns(base);
    // This draw sends the blocks marked in the device structure before it draws.
    DeviceConstantsSent(0, LoadBE64(device + 0));
    DeviceConstantsSent(1, LoadBE64(device + 8));
    // How far each shader reads, from the shader file (flags bit 2: bits 24-30
    // are the blocks of four registers; 0 there means none at all).
    auto constant_bytes = [](uint32_t flags) {
        return (flags & 4) != 0 ? std::max(1u, (flags >> 24) & 0x7Fu) * 64u : 4096u;
    };
    const UploadSpan cb_vs =
        StageConstantBuffer(device + dev::kVsFloatConstants, 0, constant_bytes(vs_rec->flags));
    const UploadSpan cb_ps =
        StageConstantBuffer(device + dev::kPsFloatConstants, 1, constant_bytes(ps_rec->flags));
    const UploadSpan cb_shared = ArenaTake(1024, 256);
    if (!cb_vs || !cb_ps || !cb_shared) return kNoMemory;

    // The viewport, from the scale and offset the device holds for it.
    const uint8_t* vp = device + dev::kViewportScaleOffset;
    const float x_scale = LoadBEFloat(vp), x_offset = LoadBEFloat(vp + 4);
    const float y_scale = LoadBEFloat(vp + 8), y_offset = LoadBEFloat(vp + 12);
    const float z_scale = LoadBEFloat(vp + 16), z_offset = LoadBEFloat(vp + 20);
    const float half_w = x_scale < 0 ? -x_scale : x_scale, half_h = y_scale < 0 ? -y_scale : y_scale;
    plume::RenderViewport viewport(x_offset - half_w, y_offset - half_h, half_w * 2.0f, half_h * 2.0f, z_offset,
                                   z_offset + z_scale);
    if (!(viewport.width >= 1.0f) || !(viewport.height >= 1.0f)) {
        viewport = plume::RenderViewport(0.0f, 0.0f, float(targets.color->width), float(targets.color->height));
    }

    // RL_PLUME_TRACE_PS=<pixel shader hash>: say what the first few draws with
    // that shader sample and with which constants.
    static const uint64_t trace_ps = [] {
        const char* p = std::getenv("RL_PLUME_TRACE_PS");
        return p != nullptr ? std::strtoull(p, nullptr, 16) : 0ull;
    }();
    static uint32_t traced = 0;
    const bool trace = trace_ps != 0 && ps_hash == trace_ps && traced < 6;
    if (trace) {
        ++traced;
        std::string text;
        for (uint32_t c = 0; c < 8; ++c) {
            const float* f = reinterpret_cast<const float*>(g_stage_constants[1].bytes + 16 * c);
            text += fmt::format(" c{} {:g},{:g},{:g},{:g}", c, f[0], f[1], f[2], f[3]);
        }
        REXLOG_WARN("rl_plume: trace frame {} vs {:016x} target {}x{} format {} blend {:08X} ps constants:{}", g_swaps,
                    vs_hash, targets.color->width, targets.color->height, targets.surface_format, key.blend, text);
    }

    // RL_PLUME_TRACE_VS=<vertex shader hash>: once every 300 frames, say for
    // each draw with that shader what its constants hold in c13, c28-c35 and
    // c36-c235 (the largest value) and how many of them were written directly.
    static const uint64_t trace_vs = [] {
        const char* p = std::getenv("RL_PLUME_TRACE_VS");
        return p != nullptr ? std::strtoull(p, nullptr, 16) : 0ull;
    }();
    if (trace_vs != 0 && vs_hash == trace_vs && g_swaps % 300 == 150) {
        static uint64_t frame = 0;
        static uint32_t lines = 0;
        if (frame != g_swaps) { frame = g_swaps; lines = 0; }
        if (lines++ < 80) {
            const float* f = reinterpret_cast<const float*>(g_stage_constants[0].bytes);
            auto range = [&](uint32_t first, uint32_t last) {
                float largest = 0.0f;
                uint32_t direct = 0;
                for (uint32_t r = first; r <= last; ++r) {
                    for (uint32_t k = 0; k < 4; ++k) largest = std::max(largest, std::fabs(f[4 * r + k]));
                    direct += g_direct_valid[0][r] ? 1u : 0u;
                }
                return fmt::format("largest {:g} direct {}", largest, direct);
            };
            std::string osc;
            for (uint32_t r = 28; r < 36; ++r) osc += fmt::format(" [{:g} {:g} {:g} {:g}]", f[4 * r], f[4 * r + 1], f[4 * r + 2], f[4 * r + 3]);
            REXLOG_WARN("rl_plume: vs trace frame {} draw {}: c13 {:g},{:g},{:g},{:g} (direct {}) c28-c35 {} c36-c235 {} count {} indexed {} c28-c35:{}",
                        g_swaps, lines, f[52], f[53], f[54], f[55], int(g_direct_valid[0][13]), range(28, 35), range(36, 235),
                        call.indexed ? call.index_count : call.vertex_count, call.indexed, osc);
        }
    }

    // The shared block (XenosRecomp's layout): heap slots of each sampler's 2D
    // texture in c0-c3, of its 3D texture in c4-c7, of its cube texture in
    // c8-c11, of its sampler in c12-c15; then the bool constants, the swapped
    // texture coordinates, the half-pixel offset and the alpha threshold.
    part.emplace(kTimeTextures);
    uint32_t shared[64][4] = {};
    // Only the samplers the two shaders read, where the shader file says which
    // (flags bit 1, the samplers in bits 8-23): a fetch constant nothing reads
    // can be left over from an earlier draw and name memory that is no longer
    // a texture.
    uint32_t sampled = 0xFFFF;
    {
        const uint32_t vs_flags = vs_rec->flags, ps_flags = ps_rec->flags;
        if ((vs_flags & 2) != 0 && (ps_flags & 2) != 0) sampled = ((vs_flags | ps_flags) >> 8) & 0xFFFF;
    }
    for (uint32_t s = 0; s < 16; ++s) {
        if ((sampled & (1u << s)) == 0 && !trace) continue;
        // The same fetch constant as the last draw that used this sampler, in
        // the same frame, names the same texture and sampler: nothing to look
        // up. Not for a picture the game resolved into, which may have to be
        // made readable again, and not across a resolve.
        const uint8_t* raw_fetch = device + dev::kTextureFetch + 24 * s;
        FetchMemo& memo = g_fetch_memo[s];
        if (!trace && memo.frame == g_swaps && memo.epoch == g_fetch_epoch && std::memcmp(memo.raw, raw_fetch, 24) == 0) {
            shared[memo.row + s / 4][s % 4] = memo.slot;
            shared[12 + s / 4][s % 4] = memo.sampler;
            continue;
        }
        memo.frame = UINT64_MAX;
        const DecodedTexture t = DecodeTextureFetch(device + dev::kTextureFetch + 24 * s);
        if (trace && (LoadBE32(device + dev::kTextureFetch + 24 * s) & 3) == 2) {
            auto r = g_resolved.find(t.base_address);
            REXLOG_WARN("rl_plume: trace   sampler {}: {:08X} {}x{} format {} endian {} order {:03X} dimension {} {}", s,
                        t.base_address, t.width, t.height, t.format, t.endianness, t.swizzle, t.dimension,
                        r != g_resolved.end() ? fmt::format("resolved image {}x{}", r->second.width, r->second.height)
                                              : std::string("from guest memory"));
        }
        if (!t.valid) continue;
        uint32_t row = 0, slot = 0;
        bool remember = false;
        if (t.dimension == 1) {
            slot = EnsureTexture2D(t, base);
            remember = g_resolved.find(t.base_address) == g_resolved.end();
        } else if (t.dimension == 2) {
            row = 4;
            slot = EnsureTexture3D(t, base);
            remember = true;   // read again at most once a frame, at its first use
        } else if (t.dimension == 3) {
            row = 8;
            slot = EnsureTextureCube(t, base);
            remember = true;
        } else {
            continue;
        }
        shared[row + s / 4][s % 4] = slot;
        const uint32_t sampler = EnsureSampler(t);
        shared[12 + s / 4][s % 4] = sampler;
        if (remember && !trace) {
            std::memcpy(memo.raw, raw_fetch, 24);
            memo.row = row;
            memo.slot = slot;
            memo.sampler = sampler;
            memo.epoch = g_fetch_epoch;
            memo.frame = g_swaps;
        }
    }
    shared[16][0] = (LoadBE32(device + dev::kVsBools) & 0xFFFFu) | (LoadBE32(device + dev::kPsBools) << 16);
    // Direct3D 9 puts pixel centres on whole numbers and the host puts them on
    // halves; with the console's own half-pixel offset off (bit 0 of
    // PA_SU_VTX_CNTL clear) the picture moves by half a pixel.
    if ((LoadBE32(device + dev::kVtxCntl) & 1u) == 0) {
        const float half_pixel[2] = {1.0f / viewport.width, -1.0f / viewport.height};
        std::memcpy(&shared[16][2], half_pixel, sizeof(half_pixel));
    }
    const float alpha_ref = alpha_to_mask ? 0.5f : LoadBEFloat(device + dev::kAlphaRef);
    std::memcpy(&shared[17][0], &alpha_ref, sizeof(alpha_ref));
    // Game pixels per host pixel, for the shaders that read the pixel position.
    // When the picture's shape is not 16:9 this is right down the picture
    // only: across it would be 1280 / g_wide_w, which the shaders are not
    // given yet (they take one number). Not seen on screen (2026-12-22: the
    // start line at 21:9 with the across number instead differs only by the
    // waving grass and the clock).
    const float pixel_scale = 720.0f / float(g_wide_h);
    std::memcpy(&shared[17][1], &pixel_scale, sizeof(pixel_scale));
    std::memcpy(cb_shared.cpu, shared, sizeof(shared));

    // After the textures: a resolved texture made readable is a barrier, and
    // the targets are set again after one.
    part.emplace(kTimeRecord);
    if (ps_hash == kBrightnessShader) RecordBrightness(DecodeTextureFetch(device + dev::kTextureFetch), viewport);
    BindTargets(targets);
    static const bool set_all = std::getenv("RL_PLUME_SET_ALL") != nullptr;   // every draw sets everything, as before
    if (set_all) g_rec = Recorded();
    if (g_rec.pipeline != pipeline) {
        g_cmd->setPipeline(pipeline);
        g_rec.pipeline = pipeline;
    }
    const bool set_layout = !g_rec.layout;
    if (set_layout) g_cmd->setGraphicsPipelineLayout(g_pipeline_layout.get());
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
    if (set_layout) {
        // The four heaps: the same sets for every draw; what a draw reads from
        // them is in its shared block.
        g_cmd->setGraphicsDescriptorSet(g_texture_set.get(), 0);
        g_cmd->setGraphicsDescriptorSet(g_texture3d_set.get(), 1);
        g_cmd->setGraphicsDescriptorSet(g_cube_set.get(), 2);
        g_cmd->setGraphicsDescriptorSet(g_sampler_set.get(), 3);
        g_rec.layout = true;
    }
    // The scissor: the game's rectangle when it has one on (left, top, right,
    // bottom at device +12924), kept inside the target.
    plume::RenderRect scissor(0, 0, int32_t(targets.color->width), int32_t(targets.color->height));
    if (LoadBE32(device + dev::kScissorEnable) != 0) {
        const uint8_t* r = device + 12924;
        scissor.left = std::clamp(int32_t(LoadBE32(r)), 0, scissor.right);
        scissor.top = std::clamp(int32_t(LoadBE32(r + 4)), 0, scissor.bottom);
        scissor.right = std::clamp(int32_t(LoadBE32(r + 8)), scissor.left, scissor.right);
        scissor.bottom = std::clamp(int32_t(LoadBE32(r + 12)), scissor.top, scissor.bottom);
    }
    // The game's 2D in the centre block (Hud2DKindOf): its vertices were
    // squeezed when they were converted; a scissor of its own goes with them.
    bool viewport_centred = false;
    if (hud2d == k2DViewport) {
        int32_t position_offset = -1;
        for (const ElementPlan& e : layout.plan) {
            if (e.slot == 0 && e.position && e.kind == kFeedCopy && e.endian == 2 && e.float_components >= 2) {
                position_offset = int32_t(e.src_offset);
            }
        }
        viewport_centred = HudQuadInside(sources[0].data, sources[0].stride, sources[0].size, position_offset);
        if (viewport_centred && rl_hud::RingAtEdge()) hud_side = 1;
    }
    const bool scissor_centred = Hud2DOn() && (hud2d == k2D || hud2d == k2DLayer || viewport_centred) &&
                                 LoadBE32(device + dev::kScissorEnable) != 0;
    const int viewport_side = viewport_centred ? hud_side : 0, scissor_side = scissor_centred ? hud_side : 0;
    if (!g_rec.viewport_valid || g_rec.viewport_centred != viewport_centred ||
        g_rec.viewport_side != viewport_side || g_rec.viewport.x != viewport.x ||
        g_rec.viewport.y != viewport.y || g_rec.viewport.width != viewport.width ||
        g_rec.viewport.height != viewport.height || g_rec.viewport.minDepth != viewport.minDepth ||
        g_rec.viewport.maxDepth != viewport.maxDepth) {
        const plume::RenderViewport host_viewport =
            viewport_centred ? CentredViewport(viewport, viewport_side) : HostViewport(viewport);
        g_cmd->setViewports(&host_viewport, 1);
        g_rec.viewport = viewport;
        g_rec.viewport_valid = true;
        g_rec.viewport_centred = viewport_centred;
        g_rec.viewport_side = viewport_side;
    }
    if (!g_rec.scissor_valid || g_rec.scissor_centred != scissor_centred || g_rec.scissor_side != scissor_side ||
        g_rec.scissor.left != scissor.left || g_rec.scissor.top != scissor.top || g_rec.scissor.right != scissor.right ||
        g_rec.scissor.bottom != scissor.bottom) {
        const plume::RenderRect host_scissor = scissor_centred ? CentredRect(scissor, scissor_side) : HostRect(scissor);
        g_cmd->setScissors(&host_scissor, 1);
        g_rec.scissor = scissor;
        g_rec.scissor_valid = true;
        g_rec.scissor_centred = scissor_centred;
        g_rec.scissor_side = scissor_side;
    }
    g_cmd->setVertexBuffers(0, views, uint32_t(layout.streams.size()), layout.slots.data());
    if (call.indexed) {
        g_cmd->setIndexBuffer(&index_view);
        g_cmd->drawIndexedInstanced(call.index_count, 1, host_start_index, host_base_vertex, 0);
    } else {
        g_cmd->drawInstanced(host_count, 1, host_first_vertex, 0);
    }
    return kDrawn;
}

// D3DDevice_ClearF(device, flags, rectangle, colour, z in f1, stencil). The low
// four flag bits are the colour channels, 0x10 is depth, 0x20 is stencil.
void ClearF(const PPCContext& ctx, const uint8_t* base) {
    const uint8_t* device = rl_guest_mem::Resolve(base, ctx.r3.u32, 13000);
    DrawTargets targets;
    if (device == nullptr || !InitLocked() || !EnsureResources() || !FindTargets(device, base, targets)) return;
    if (!OpenFrame()) return;
    // A clear fills the target, so there is nothing to make black first.
    const uint32_t flags = ctx.r4.u32;
    const bool whole = !GuestPtr(ctx.r5.u32);
    if (whole && (flags & 0xF) != 0) targets.color->fresh = false;
    if (whole && (flags & 0x10) != 0 && targets.depth != nullptr) targets.depth->fresh = false;
    BindTargets(targets);
    plume::RenderRect rect;
    const plume::RenderRect* rects = nullptr;
    if (!whole) {
        if (const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r5.u32, 16)) {
            rect = HostRect(plume::RenderRect(int32_t(LoadBE32(p)), int32_t(LoadBE32(p + 4)),
                                              int32_t(LoadBE32(p + 8)), int32_t(LoadBE32(p + 12))));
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
    if ((flags & 0x30) != 0 && targets.depth != nullptr) {
        const uint8_t stencil = uint8_t(ctx.r8.u32 & 0xFF);
        g_cmd->clearDepthStencil((flags & 0x10) != 0, (flags & 0x20) != 0, float(ctx.f1.f64), stencil, rects,
                                 rects != nullptr ? 1 : 0);
        if ((flags & 0x20) != 0) {
            std::vector<uint8_t>& values = targets.depth->stencil_values;
            if (whole) values.clear();
            if (std::find(values.begin(), values.end(), stencil) == values.end()) values.push_back(stencil);
        }
    }
}

// RL_PLUME_DUMP_PASSES=<frame>: write what every resolve of that frame left in
// its destination as rl_frames/pass_<frame>_<n>_<address>_<w>x<h>.ppm, to see
// where in a frame a picture goes wrong. The copies are recorded with the
// frame and read once it has run.
// RL_PLUME_HASH_FRAMES=<frame>:<count>: for each of those frames one log line with a
// checksum of the finished picture, to compare two builds frame by frame.
struct PassDump {
    std::unique_ptr<plume::RenderBuffer> buffer;
    uint32_t width = 0, height = 0, row_texels = 0, address = 0, index = 0;
    plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
};
std::vector<PassDump> g_pass_dumps;
uint64_t DumpPassesFrame() {
    static const uint64_t frame = [] {
        const char* p = std::getenv("RL_PLUME_DUMP_PASSES");
        return p != nullptr ? std::strtoull(p, nullptr, 10) : 0ull;
    }();
    return frame;
}

bool HashFramesNow() {
    static uint64_t first = 0;
    static const uint64_t count = [] {
        const char* p = std::getenv("RL_PLUME_HASH_FRAMES");
        char* end = nullptr;
        if (p != nullptr) first = std::strtoull(p, &end, 10);
        return p != nullptr && *end == ':' ? std::strtoull(end + 1, nullptr, 10) : 0ull;
    }();
    return count != 0 && g_swaps >= first && g_swaps - first < count;
}

void RecordPassDump(HostImage& image, uint32_t address, bool finished = false) {
    const bool dump = DumpPassesFrame() != 0 && g_swaps == DumpPassesFrame();
    if ((finished ? !HashFramesNow() : !dump) || g_pass_dumps.size() >= 96) return;
    if (image.format != plume::RenderFormat::B8G8R8A8_UNORM && image.format != plume::RenderFormat::R8G8B8A8_UNORM &&
        image.format != plume::RenderFormat::R32_FLOAT && image.format != plume::RenderFormat::R16G16_FLOAT) {
        return;
    }
    PassDump d;
    d.width = HostW(image.width);
    d.height = HostH(image.height);
    d.row_texels = (d.width + 63u) & ~63u;   // rows of a multiple of 256 bytes
    d.address = address;
    d.index = uint32_t(g_pass_dumps.size());
    d.format = image.format;
    d.buffer = g_device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(d.row_texels) * 4 * d.height));
    if (d.buffer == nullptr) return;
    Transition(image, plume::RenderTextureLayout::COPY_SOURCE);
    g_cmd->copyTextureRegion(
        plume::RenderTextureCopyLocation::PlacedFootprint(d.buffer.get(), image.format, d.width, d.height, 1, d.row_texels),
        plume::RenderTextureCopyLocation::Subresource(image.texture.get()));
    g_fb_dirty = true;
    g_pass_dumps.push_back(std::move(d));
}

void WritePassDumps() {
    if (!g_pass_dumps.empty() && HashFramesNow()) {
        const PassDump& d = g_pass_dumps.back();
        if (const auto* p = static_cast<const uint8_t*>(d.buffer->map())) {
            uint64_t sum = Fnv(nullptr, 0);
            for (uint32_t y = 0; y < d.height; ++y) sum = Fnv(p + size_t(y) * d.row_texels * 4, size_t(d.width) * 4, sum);
            d.buffer->unmap();
            REXLOG_WARN("rl_plume: checksum of frame {}: {:016x}", g_swaps, sum);
        }
        g_pass_dumps.clear();
        return;
    }
    for (PassDump& d : g_pass_dumps) {
        const auto* p = static_cast<const uint8_t*>(d.buffer->map());
        if (p == nullptr) continue;
        std::error_code ec;
        const auto dir = rex::filesystem::GetExecutableFolder() / "rl_frames";
        std::filesystem::create_directories(dir, ec);
        std::ofstream out(dir / fmt::format("pass_{}_{:02}_{:08X}_{}x{}.ppm", DumpPassesFrame(), d.index, d.address,
                                            d.width, d.height),
                          std::ios::binary);
        out << "P6\n" << d.width << " " << d.height << "\n255\n";
        std::vector<uint8_t> row(size_t(d.width) * 3);
        auto to_byte = [](float v) { return uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        for (uint32_t y = 0; y < d.height; ++y) {
            const uint8_t* src = p + size_t(y) * d.row_texels * 4;
            for (uint32_t x = 0; x < d.width; ++x) {
                const uint8_t* t = src + 4 * x;
                uint8_t* o = row.data() + 3 * x;
                if (d.format == plume::RenderFormat::B8G8R8A8_UNORM) {
                    o[0] = t[2]; o[1] = t[1]; o[2] = t[0];
                } else if (d.format == plume::RenderFormat::R8G8B8A8_UNORM) {
                    o[0] = t[0]; o[1] = t[1]; o[2] = t[2];
                } else if (d.format == plume::RenderFormat::R32_FLOAT) {
                    float f;
                    std::memcpy(&f, t, 4);
                    o[0] = o[1] = o[2] = to_byte(f);
                } else {
                    uint16_t h[2];
                    std::memcpy(h, t, 4);
                    o[0] = to_byte(HalfToFloat(h[0]));
                    o[1] = to_byte(HalfToFloat(h[1]));
                    o[2] = 0;
                }
            }
            out.write(reinterpret_cast<const char*>(row.data()), std::streamsize(row.size()));
        }
        d.buffer->unmap();
    }
    if (!g_pass_dumps.empty()) REXLOG_WARN("rl_plume: wrote {} pass pictures of frame {}", g_pass_dumps.size(), DumpPassesFrame());
    g_pass_dumps.clear();
}

// The mean of a multisampled colour target's samples inside `rect`, in a picture of its own;
// null when there is no memory for one: antialiasing then steps down at the next Swap.
HostImage* FlatColour(HostImage& source, const plume::RenderRect& rect) {
    if (source.flat == nullptr) {
        auto flat = std::make_unique<HostImage>();
        flat->texture = g_device->createTexture(
            plume::RenderTextureDesc::ColorTarget(HostW(source.width), HostH(source.height), source.format));
        if (flat->texture == nullptr) {
            g_aa_give_up = "no memory for a copy of the picture";
            return nullptr;
        }
        flat->width = source.width;
        flat->height = source.height;
        flat->format = source.format;
        source.flat = std::move(flat);
    }
    Transition(source, plume::RenderTextureLayout::RESOLVE_SOURCE);
    Transition(*source.flat, plume::RenderTextureLayout::RESOLVE_DEST);
    if (rect.right > rect.left && rect.bottom > rect.top) {
        g_cmd->resolveTextureRegion(source.flat->texture.get(), uint32_t(rect.left), uint32_t(rect.top),
                                    source.texture.get(), &rect);
    }
    g_fb_dirty = true;
    return source.flat.get();
}

// D3DDevice_Resolve(device, flags, source rectangle, destination texture,
// destination point, level, slice, clear colour, ...): copy what is in the
// current target into a texture. Flags: bits 0-2 the source (0-3 a colour
// target, 4 depth), 0x100 and 0x200 clear the colour and the depth target
// afterwards. The copy goes into the host image kept for the destination's
// address, which is what a later draw gets when a sampler names that address.
void Resolve(const PPCContext& ctx, const uint8_t* base) {
    ++g_fetch_epoch;
    const uint32_t flags = ctx.r4.u32;
    const uint8_t* device = rl_guest_mem::Resolve(base, ctx.r3.u32, 13000);
    DrawTargets targets;
    DecodedTexture dest;
    if (device == nullptr || !InitLocked() || !EnsureResources() || !FindTargets(device, base, targets)) return;
    if (!TextureObject(ctx.r6.u32, base, dest)) {
        SayOnce("a resolve into something that is not a 2D texture");
        return;
    }
    const uint32_t source_select = flags & 0x7;
    HostImage* source = source_select == 4 ? targets.depth : source_select == 0 ? targets.color : nullptr;
    if (source == nullptr) {
        SayOnce(fmt::format("a resolve from source {}", source_select));
        return;
    }
    const bool from_depth = source->is_depth;
    if (!OpenFrame()) return;

    // An exponent bias (the top six flag bits, signed) multiplies what is
    // copied by a power of two; a plain copy cannot, so that resolve is drawn.
    const int32_t bias = int32_t(flags) >> 26;
    // So is a resolve of depth: the depth target is read as a texture.
    const bool scaled = bias != 0 || from_depth;
    const plume::RenderFormat host_format = from_depth ? plume::RenderFormat::R32_FLOAT : source->format;
    HostImage& image = g_resolved[dest.base_address];
    if (image.texture == nullptr || image.width != dest.width || image.height != dest.height ||
        image.format != host_format || (scaled && !image.renderable)) {
        // A new picture gets a new slot: draws already recorded, or in the
        // frame still running, read the old one through the old slot.
        if (image.texture != nullptr) {
            Retire(image);
            ReleaseTextureSlot(image.slot);
            image.slot = 0;
        }
        auto texture = g_device->createTexture(
            scaled ? plume::RenderTextureDesc::ColorTarget(HostW(dest.width), HostH(dest.height), host_format)
                   : plume::RenderTextureDesc::Texture2D(HostW(dest.width), HostH(dest.height), 1, host_format));
        if (texture == nullptr) return;
        image.slot = TakeTextureSlot();
        if (image.slot == 0) return;
        image.texture = std::move(texture);
        image.renderable = scaled;
        image.width = dest.width;
        image.height = dest.height;
        image.format = host_format;
        image.layout = plume::RenderTextureLayout::UNKNOWN;
        g_texture_set->setTexture(image.slot, image.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        if (g_resolved.size() <= 32) {
            REXLOG_WARN("rl_plume: resolve destination {:08X} {}x{} format {} ({}) in heap slot {}", dest.base_address,
                        dest.width, dest.height, dest.format, from_depth ? "from depth" : "from colour", image.slot);
        }
    }

    // The source rectangle, and where its corner lands in the destination:
    // the same place unless the game gives a point.
    int32_t x0 = 0, y0 = 0, x1 = int32_t(source->width), y1 = int32_t(source->height);
    if (GuestPtr(ctx.r5.u32)) {
        if (const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r5.u32, 16)) {
            x0 = int32_t(LoadBE32(p));
            y0 = int32_t(LoadBE32(p + 4));
            x1 = int32_t(LoadBE32(p + 8));
            y1 = int32_t(LoadBE32(p + 12));
        }
    }
    int32_t dx = x0, dy = y0;
    const bool has_point = GuestPtr(ctx.r7.u32);
    if (has_point) {
        if (const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r7.u32, 8)) {
            dx = int32_t(LoadBE32(p));
            dy = int32_t(LoadBE32(p + 4));
        }
    }
    static uint32_t said = 0;
    if (said < 12) {
        ++said;
        REXLOG_WARN("rl_plume: resolve flags {:08X} rect {},{}..{},{} to {:08X} at {},{} ({})", flags, x0, y0, x1, y1,
                    dest.base_address, dx, dy, has_point ? "point given" : "no point given");
    }
    x0 = std::clamp(x0, 0, int32_t(source->width));
    x1 = std::clamp(x1, x0, int32_t(source->width));
    y0 = std::clamp(y0, 0, int32_t(source->height));
    y1 = std::clamp(y1, y0, int32_t(source->height));
    if (dx < 0 || dy < 0 || dx >= int32_t(image.width) || dy >= int32_t(image.height)) return;
    x1 = std::min(x1, x0 + int32_t(image.width) - dx);
    y1 = std::min(y1, y0 + int32_t(image.height) - dy);
    image.generation += 1;
    if (from_depth) {
        image.stencil_values = source->stencil_values;
        image.stencil_source = source;
    }
    if (x1 > x0 && y1 > y0 && scaled) {
        Transition(image, plume::RenderTextureLayout::COLOR_WRITE);
        const plume::RenderFramebuffer* fb = FramebufferFor(image.texture.get(), nullptr);
        const plume::RenderViewport viewport =
            HostViewport(plume::RenderViewport(float(dx), float(dy), float(x1 - x0), float(y1 - y0)));
        const float uv_rect[4] = {float(x0) / float(source->width), float(y0) / float(source->height),
                                  float(x1 - x0) / float(source->width), float(y1 - y0) / float(source->height)};
        HostImage* from = source;
        if (source->samples > 1 && !from_depth) {
            from = FlatColour(*source, HostRect(plume::RenderRect(x0, y0, x1, y1)));
            if (from == nullptr) return;
        }
        Blit(*from, fb, image.format, viewport, uv_rect, from_depth ? 1.0f : std::ldexp(1.0f, bias), false);
        source->fresh = false;
    } else if (x1 > x0 && y1 > y0) {
        const bool mean = source->samples > 1;   // of the samples
        Transition(*source, mean ? plume::RenderTextureLayout::RESOLVE_SOURCE : plume::RenderTextureLayout::COPY_SOURCE);
        Transition(image, mean ? plume::RenderTextureLayout::RESOLVE_DEST : plume::RenderTextureLayout::COPY_DEST);
        // HostX and HostY round each edge on their own, so a box that lands at
        // a different place than it starts at could come out a pixel larger
        // than the room left in the destination: kept inside it (D3D12 refuses
        // the copy otherwise). At 16:9 and a whole number nothing is cut.
        const int32_t hx0 = HostX(x0), hdx = HostX(dx), hy0 = HostY(y0), hdy = HostY(dy);
        const int32_t hx1 = std::min(HostX(x1), hx0 + int32_t(HostW(image.width)) - hdx);
        const int32_t hy1 = std::min(HostY(y1), hy0 + int32_t(HostH(image.height)) - hdy);
        if (hx1 > hx0 && hy1 > hy0 && mean) {
            const plume::RenderRect rect(hx0, hy0, hx1, hy1);
            g_cmd->resolveTextureRegion(image.texture.get(), uint32_t(hdx), uint32_t(hdy), source->texture.get(), &rect);
        } else if (hx1 > hx0 && hy1 > hy0) {
            const plume::RenderBox box(hx0, hy0, hx1, hy1);
            g_cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(image.texture.get()),
                                     plume::RenderTextureCopyLocation::Subresource(source->texture.get()),
                                     uint32_t(hdx), uint32_t(hdy), 0, &box);
        }
        g_fb_dirty = true;
        source->fresh = false;
    }
    RecordPassDump(image, dest.base_address);
    if (from_depth) {
        // The 8888 views of this depth, now, while the stencil is the scene's.
        // (A tiled frame resolves in three pieces; each time the whole view
        // is made again, which the last piece leaves complete.)
        for (auto& [key, view] : g_depth_views) {
            if (key.first == dest.base_address && view.image.texture != nullptr && view.image.width == image.width &&
                view.image.height == image.height) {
                BuildDepthView(view, image);
            }
        }
    }
    if ((flags & 0x300) != 0) {
        BindTargets(targets);
        if ((flags & 0x100) != 0) {
            float c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (GuestPtr(ctx.r10.u32)) {
                if (const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r10.u32, 16)) {
                    for (uint32_t i = 0; i < 4; ++i) c[i] = LoadBEFloat(p + 4 * i);
                }
            }
            g_cmd->clearColor(0, plume::RenderColor(c[0], c[1], c[2], c[3]));
        }
        // (The stencil value of this clear is an argument on the stack, not read: stencil is left.)
        if ((flags & 0x200) != 0 && targets.depth != nullptr) g_cmd->clearDepthStencil(true, false, float(ctx.f1.f64), 0);
    }
}

// D3DDevice_BeginTiling(device, flags, count, tile rectangles, ...): the frame
// the tiles cover is the size the bracket's draws are made at.
void BeginTiling(const PPCContext& ctx, const uint8_t* base) {
    g_in_tiling = true;
    g_tiling_w = g_tiling_h = 0;
    if (!GuestPtr(ctx.r6.u32)) return;
    for (uint32_t k = 0; k < ctx.r5.u32 && k < 16; ++k) {
        const uint8_t* p = rl_guest_mem::Resolve(base, ctx.r6.u32 + 16 * k, 16);
        if (p == nullptr) break;
        g_tiling_w = std::max(g_tiling_w, LoadBE32(p + 8));
        g_tiling_h = std::max(g_tiling_h, LoadBE32(p + 12));
    }
    if (g_tiling_w > 8192 || g_tiling_h > 8192) g_tiling_w = g_tiling_h = 0;
}

// ---------------------------------------------------------------- the overlay
//
// The SDK's overlay (the settings screen on F4 and whatever else the app adds
// as a dialog) is Dear ImGui, drawn by the SDK's ImGuiDrawer. Under this
// renderer the GPU plugin declines presentation, so the SDK has nothing to
// draw it with: the app makes the drawer itself (src/main.cpp), and this is
// the back end it draws through, straight onto the window's image after the
// game's picture and before the present. The same pass as daytona_recomp's
// (src/dt_plume.cpp there), so that the two ports share their screens.

std::unique_ptr<plume::RenderPipelineLayout> g_imgui_layout;
std::unique_ptr<plume::RenderPipeline> g_imgui_pipeline;
std::unique_ptr<plume::RenderShader> g_imgui_vs_shader;
std::unique_ptr<plume::RenderShader> g_imgui_ps_shader;
std::unique_ptr<plume::RenderSampler> g_imgui_sampler_linear;
std::unique_ptr<plume::RenderSampler> g_imgui_sampler_nearest;
std::unique_ptr<plume::RenderDescriptorSet> g_imgui_smp_linear;
std::unique_ptr<plume::RenderDescriptorSet> g_imgui_smp_nearest;
rex::ui::ImGuiDrawer* g_imgui_drawer = nullptr;   // the SDK's drawer, handed over by main.cpp (not owned)
std::function<void()> g_imgui_predraw;            // app hook, runs inside SwapLocked before each overlay Draw
std::function<void()> g_imgui_prepare;            // app hook, outside the overlay's pass (SetOverlayPrepare)
bool g_imgui_font_warmed = false;                 // the font atlas has been uploaded
// Valid only while the overlay pass records (set around ImGuiDrawer::Draw).
plume::RenderCommandList* g_imgui_cmd = nullptr;
uint32_t g_imgui_rt_w = 0;
uint32_t g_imgui_rt_h = 0;

// The pipeline, samplers and layout of the pass, made at its first use.
bool BuildImGuiPass() {
    if (g_imgui_pipeline != nullptr) return true;
    if (g_device == nullptr) return false;

    const bool spirv = (g_shader_format == plume::RenderShaderFormat::SPIRV);
    const void* vs_blob = spirv ? static_cast<const void*>(rl_imgui_blobs::kImGuiVsSpirv)
                                : static_cast<const void*>(rl_imgui_blobs::kImGuiVs);
    const size_t vs_size = spirv ? rl_imgui_blobs::kImGuiVsSpirv_size : rl_imgui_blobs::kImGuiVs_size;
    const void* ps_blob = spirv ? static_cast<const void*>(rl_imgui_blobs::kImGuiPsSpirv)
                                : static_cast<const void*>(rl_imgui_blobs::kImGuiPs);
    const size_t ps_size = spirv ? rl_imgui_blobs::kImGuiPsSpirv_size : rl_imgui_blobs::kImGuiPs_size;
    g_imgui_vs_shader = g_device->createShader(vs_blob, vs_size, "main_vs", g_shader_format);
    g_imgui_ps_shader = g_device->createShader(ps_blob, ps_size, "main_ps", g_shader_format);
    if (g_imgui_vs_shader == nullptr || g_imgui_ps_shader == nullptr) {
        REXLOG_WARN("rl_plume: overlay shaders failed to load as {}", spirv ? "SPIR-V" : "DXIL");
        return false;
    }

    plume::RenderPipelineLayoutBuilder lb;
    // begin(isLocal = false, allowInputLayout = true): "isLocal" is the ray tracing local root
    // signature flag and would reject the pipeline.
    lb.begin(false, true);
    plume::RenderDescriptorSetBuilder tex;
    tex.begin();
    tex.addTexture(0);
    tex.end();
    lb.addDescriptorSet(tex);   // space0: the texture (font atlas, icons, a 1x1 white)
    plume::RenderDescriptorSetBuilder smp;
    smp.begin();
    smp.addSampler(0);
    smp.end();
    lb.addDescriptorSet(smp);   // space1: linear or nearest
    // b0 space2 (D3D12 root constants) / the Vulkan push-constant block: scale.xy + translate.xy.
    lb.addPushConstant(0, 2, 4 * sizeof(float), plume::RenderShaderStageFlag::VERTEX);
    lb.end();
    g_imgui_layout = lb.create(g_device.get());

    g_imgui_smp_linear = smp.create(g_device.get());
    g_imgui_smp_nearest = smp.create(g_device.get());
    plume::RenderSamplerDesc sd;
    sd.minFilter = plume::RenderFilter::LINEAR;
    sd.magFilter = plume::RenderFilter::LINEAR;
    sd.addressU = plume::RenderTextureAddressMode::CLAMP;
    sd.addressV = plume::RenderTextureAddressMode::CLAMP;
    sd.addressW = plume::RenderTextureAddressMode::CLAMP;
    g_imgui_sampler_linear = g_device->createSampler(sd);
    sd.minFilter = plume::RenderFilter::NEAREST;
    sd.magFilter = plume::RenderFilter::NEAREST;
    g_imgui_sampler_nearest = g_device->createSampler(sd);
    if (g_imgui_layout == nullptr || g_imgui_smp_linear == nullptr || g_imgui_smp_nearest == nullptr ||
        g_imgui_sampler_linear == nullptr || g_imgui_sampler_nearest == nullptr) {
        REXLOG_WARN("rl_plume: overlay layout/samplers failed");
        return false;
    }
    g_imgui_smp_linear->setSampler(0, g_imgui_sampler_linear.get());
    g_imgui_smp_nearest->setSampler(0, g_imgui_sampler_nearest.get());

    // rex::ui::ImmediateVertex: x,y,u,v float; color RGBA8 (matches ImDrawVert).
    static const plume::RenderInputSlot kSlot(0, sizeof(rex::ui::ImmediateVertex));
    static const plume::RenderInputElement kElements[] = {
        {"POSITION", 0, 0, plume::RenderFormat::R32G32_FLOAT, 0, 0},
        {"TEXCOORD", 0, 1, plume::RenderFormat::R32G32_FLOAT, 0, 8},
        {"COLOR", 0, 2, plume::RenderFormat::R8G8B8A8_UNORM, 0, 16},
    };

    plume::RenderGraphicsPipelineDesc pd;
    pd.pipelineLayout = g_imgui_layout.get();
    pd.vertexShader = g_imgui_vs_shader.get();
    pd.pixelShader = g_imgui_ps_shader.get();
    pd.renderTargetFormat[0] = kColorFormat;   // the swap chain's format; NO depth target (the backbuffer fb has none)
    pd.renderTargetCount = 1;
    pd.renderTargetBlend[0] = plume::RenderBlendDesc::AlphaBlend();
    pd.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    pd.inputSlots = &kSlot;
    pd.inputSlotsCount = 1;
    pd.inputElements = kElements;
    pd.inputElementsCount = 3;
    g_imgui_pipeline = g_device->createGraphicsPipeline(pd);
    if (g_imgui_pipeline == nullptr) {
        REXLOG_WARN("rl_plume: overlay pipeline creation failed");
        return false;
    }
    REXLOG_WARN("rl_plume: overlay pass ready");
    return true;
}

// An overlay texture must not be uploaded while the overlay pass records: on a
// Steam Deck (RADV) in daytona_recomp an upload after the swap chain's image
// was acquired stopped the picture for good. So a texture made during the pass
// only gets its pixels kept and goes on a list; they are copied in at the next
// safe point, before the acquire (OverlayBeforeAcquire), and its draws are
// skipped until then. The font atlas is made safe the same way: a first Draw
// with no dialog open, at the safe point, makes the SDK create it.
class OverlayTexture;
std::mutex g_imgui_pending_mutex;                 // guards g_imgui_pending and g_overlay_graveyard
std::vector<OverlayTexture*> g_imgui_pending;     // made during the pass, pixels not copied in yet

// A texture the SDK dropped while the GPU may still use it. The SDK frees overlay textures on whatever
// thread it likes (a dialog closing inside the pre-draw hook, or the drawer's destructor at exit), and the
// destructor must NOT take g_mutex (the pre-draw hook already holds it), so retirement is on its own lock
// and stamped with the swap count; SwapLocked frees the old ones (see OverlayReleaseGraveyard).
struct DroppedOverlayTexture {
    std::unique_ptr<plume::RenderTexture> texture;
    std::unique_ptr<plume::RenderDescriptorSet> set;
    uint64_t stamp = 0;
};
std::vector<DroppedOverlayTexture> g_overlay_graveyard;
std::atomic<uint64_t> g_overlay_swaps{0};   // mirror of g_swaps, readable without g_mutex

class OverlayTexture : public rex::ui::ImmediateTexture {
 public:
    OverlayTexture(uint32_t width, uint32_t height) : ImmediateTexture(width, height) {}
    ~OverlayTexture() override {
        std::lock_guard<std::mutex> lock(g_imgui_pending_mutex);
        g_imgui_pending.erase(std::remove(g_imgui_pending.begin(), g_imgui_pending.end(), this), g_imgui_pending.end());
        if (texture != nullptr || set != nullptr) {
            DroppedOverlayTexture dropped;
            dropped.texture = std::move(texture);
            dropped.set = std::move(set);
            dropped.stamp = g_overlay_swaps.load();
            g_overlay_graveyard.push_back(std::move(dropped));
        }
    }
    std::unique_ptr<plume::RenderTexture> texture;
    std::unique_ptr<plume::RenderDescriptorSet> set;   // its own one-slot set: binding is one call per draw
    rex::ui::ImmediateTextureFilter filter = rex::ui::ImmediateTextureFilter::kLinear;
    std::vector<uint8_t> pixels;   // RGBA8, until copied in
    bool uploaded = false;
};

// Copies the pixels into the texture (recorded in this frame set's upload list) and makes it drawable.
// A false return leaves the texture able to try again: `pixels` is kept until the copy was recorded.
// Caller holds g_mutex (render thread, inside SwapLocked) and, for the pending list, g_imgui_pending_mutex
// is held by FlushOverlayUploads.
bool UploadOverlayTexture(OverlayTexture& tex) {
    if (tex.uploaded) return true;
    if (g_device == nullptr || tex.texture == nullptr) return false;
    if (!tex.pixels.empty()) {
        if (!UploadTexture(tex.texture.get(), plume::RenderFormat::R8G8B8A8_UNORM, tex.width, tex.height, 1,
                           tex.pixels.data(), tex.width * 4, tex.height, 1, 4)) {
            return false;
        }
        tex.pixels.clear();
        tex.pixels.shrink_to_fit();
    }
    plume::RenderDescriptorSetBuilder tb;
    tb.begin();
    tb.addTexture(0);
    tb.end();
    tex.set = tb.create(g_device.get());
    if (tex.set == nullptr) return false;
    // UploadTexture leaves the texture in SHADER_READ at the end of the upload list.
    tex.set->setTexture(0, tex.texture.get(), plume::RenderTextureLayout::SHADER_READ);
    tex.uploaded = true;
    REXLOG_WARN("rl_plume: overlay texture {}x{} ({})", tex.width, tex.height,
                tex.filter == rex::ui::ImmediateTextureFilter::kLinear ? "linear" : "nearest");
    return true;
}

// One try per texture per call; one that fails STAYS pending for a later frame instead of being dropped.
// The lock is held across the uploads so a texture released meanwhile (its destructor takes the same lock)
// is never touched after it is gone.
void FlushOverlayUploads() {
    std::lock_guard<std::mutex> lock(g_imgui_pending_mutex);
    if (g_imgui_pending.empty()) return;
    g_imgui_pending.erase(std::remove_if(g_imgui_pending.begin(), g_imgui_pending.end(),
                                         [](OverlayTexture* tex) { return UploadOverlayTexture(*tex); }),
                          g_imgui_pending.end());
}

// Called at the end of SwapLocked, after the wait for the frame set just switched to. A texture
// dropped while swap N recorded can still be used by frames N-1 and N; the wait at the end of swap
// N+1 covers frame N, so what was dropped a swap or more ago can go.
void OverlayReleaseGraveyard() {
    std::vector<DroppedOverlayTexture> doomed;
    {
        std::lock_guard<std::mutex> lock(g_imgui_pending_mutex);
        const uint64_t now = g_overlay_swaps.load();
        for (auto it = g_overlay_graveyard.begin(); it != g_overlay_graveyard.end();) {
            if (it->stamp + 1 <= now) {
                doomed.push_back(std::move(*it));
                it = g_overlay_graveyard.erase(it);
            } else {
                ++it;
            }
        }
    }
    // `doomed` is destroyed here, outside the lock.
}

// The SDK's ImGuiDrawer builds draw lists; this records them as plume draws.
class PlumeImmediateDrawer : public rex::ui::ImmediateDrawer {
 public:
    std::unique_ptr<rex::ui::ImmediateTexture> CreateTexture(uint32_t width, uint32_t height,
                                                             rex::ui::ImmediateTextureFilter filter, bool is_repeated,
                                                             const uint8_t* data) override {
        // The SDK asks for nullptr, never a crash, while the device is not up; it tries the font
        // atlas again at its next Draw.
        if (g_device == nullptr || data == nullptr || width == 0 || height == 0) return nullptr;
        (void)is_repeated;   // everything the overlay draws is CLAMP-friendly

        auto tex = std::make_unique<OverlayTexture>(width, height);
        tex->filter = filter;
        tex->texture = g_device->createTexture(
            plume::RenderTextureDesc::Texture2D(width, height, 1, plume::RenderFormat::R8G8B8A8_UNORM));
        if (tex->texture == nullptr) return nullptr;
        tex->pixels.assign(data, data + size_t(width) * height * 4);

        if (g_imgui_cmd != nullptr) {
            // The overlay pass is recording: no copy now. Filled at the next OverlayBeforeAcquire.
            REXLOG_WARN("rl_plume: overlay texture {}x{} made INSIDE the overlay pass; filled at the next frame", width,
                        height);
            std::lock_guard<std::mutex> lock(g_imgui_pending_mutex);
            g_imgui_pending.push_back(tex.get());
            return tex;
        }
        // Outside the pass (the first Draw, for the font): record the copy at once. Only ever called from
        // inside SwapLocked (every texture is made by ImGuiDrawer::Draw), so g_mutex is held already.
        if (!UploadOverlayTexture(*tex)) return nullptr;
        g_imgui_font_warmed = true;
        return tex;
    }

    void Begin(rex::ui::UIDrawContext& ui_draw_context, float coordinate_space_width,
               float coordinate_space_height) override {
        ImmediateDrawer::Begin(ui_draw_context, coordinate_space_width, coordinate_space_height);
        plume::RenderCommandList* cmd = g_imgui_cmd;
        if (cmd == nullptr) return;

        cmd->setPipeline(g_imgui_pipeline.get());
        cmd->setGraphicsPipelineLayout(g_imgui_layout.get());
        // The whole window, NOT the letterboxed viewport the picture was blitted into.
        const plume::RenderViewport vp(0.0f, 0.0f, float(g_imgui_rt_w), float(g_imgui_rt_h));
        cmd->setViewports(&vp, 1);
        const plume::RenderRect full(0, 0, int32_t(g_imgui_rt_w), int32_t(g_imgui_rt_h));
        cmd->setScissors(&full, 1);
        // Display coordinates to clip space. The Vulkan Y flip is in this projection, not in a viewport of
        // negative height: scissor rectangles do not flip with the viewport, and the overlay uses them.
        const bool vk = (g_shader_format == plume::RenderShaderFormat::SPIRV);
        const float xform[4] = {
            2.0f / coordinate_space_width,
            (vk ? 2.0f : -2.0f) / coordinate_space_height,
            -1.0f,
            vk ? -1.0f : 1.0f,
        };
        cmd->setGraphicsPushConstants(0, xform);
    }

    void BeginDrawBatch(const rex::ui::ImmediateDrawBatch& batch) override {
        batch_ready_ = false;
        plume::RenderCommandList* cmd = g_imgui_cmd;
        if (cmd == nullptr) return;
        batch_indexed_ = false;

        const uint32_t vsize = uint32_t(batch.vertex_count) * sizeof(rex::ui::ImmediateVertex);
        UploadSpan vb = ArenaTake(vsize, 16);
        if (!vb) return;
        std::memcpy(vb.cpu, batch.vertices, vsize);
        static const plume::RenderInputSlot kSlot(0, sizeof(rex::ui::ImmediateVertex));
        const plume::RenderVertexBufferView vview(vb.buffer->at(vb.offset), vsize);
        cmd->setVertexBuffers(0, &vview, 1, &kSlot);

        if (batch.indices != nullptr && batch.index_count > 0) {
            const uint32_t isize = uint32_t(batch.index_count) * sizeof(uint16_t);
            UploadSpan ib = ArenaTake(isize, 16);
            if (!ib) return;
            std::memcpy(ib.cpu, batch.indices, isize);
            const plume::RenderIndexBufferView iview(ib.buffer->at(ib.offset), isize, plume::RenderFormat::R16_UINT);
            cmd->setIndexBuffer(&iview);
            batch_indexed_ = true;
        }
        batch_ready_ = true;
    }

    void Draw(const rex::ui::ImmediateDraw& draw) override {
        plume::RenderCommandList* cmd = g_imgui_cmd;
        if (cmd == nullptr || !batch_ready_) return;
        if (draw.primitive_type != rex::ui::ImmediatePrimitiveType::kTriangles) {
            static bool warned = false;   // ImGui core emits triangles only
            if (!warned) {
                warned = true;
                REXLOG_WARN("rl_plume: overlay line draw skipped (no line pipeline)");
            }
            return;
        }

        auto* tex = static_cast<OverlayTexture*>(draw.texture);
        // Made during this pass (or an upload still to be retried): not filled yet, so drawn a picture later.
        if (tex != nullptr && !tex->uploaded) return;
        if (tex == nullptr || tex->set == nullptr) {
            if (EnsureWhiteTexture() == nullptr) return;
            tex = white_.get();
            if (tex->set == nullptr) return;   // made in this pass: drawable from the next picture
        }
        cmd->setGraphicsDescriptorSet(tex->set.get(), 0);
        cmd->setGraphicsDescriptorSet(tex->filter == rex::ui::ImmediateTextureFilter::kNearest ? g_imgui_smp_nearest.get()
                                                                                              : g_imgui_smp_linear.get(),
                                      1);

        if (draw.scissor) {
            uint32_t left, top, width, height;
            if (!ScissorToRenderTarget(draw, left, top, width, height)) return;
            const plume::RenderRect sc(int32_t(left), int32_t(top), int32_t(left + width), int32_t(top + height));
            cmd->setScissors(&sc, 1);
        } else {
            const plume::RenderRect full(0, 0, int32_t(g_imgui_rt_w), int32_t(g_imgui_rt_h));
            cmd->setScissors(&full, 1);
        }

        if (batch_indexed_) {
            cmd->drawIndexedInstanced(uint32_t(draw.count), 1, uint32_t(draw.index_offset), draw.base_vertex, 0);
        } else {
            cmd->drawInstanced(uint32_t(draw.count), 1, uint32_t(draw.base_vertex), 0);
        }
    }

    void EndDrawBatch() override {}

 private:
    OverlayTexture* EnsureWhiteTexture() {
        if (white_ != nullptr) return white_.get();
        const uint8_t white[4] = {0xFF, 0xFF, 0xFF, 0xFF};
        auto tex = CreateTexture(1, 1, rex::ui::ImmediateTextureFilter::kNearest, false, white);
        white_.reset(static_cast<OverlayTexture*>(tex.release()));
        return white_.get();
    }

    std::unique_ptr<OverlayTexture> white_;
    bool batch_indexed_ = false;
    bool batch_ready_ = false;   // false when there was no upload space for the batch: its draws are left out
};

// Warm the font atlas and copy in the textures the last pass asked for. Runs before the swap chain's
// image is acquired, under g_mutex.
void OverlayBeforeAcquire() {
    g_overlay_swaps.store(g_swaps);
    if (g_imgui_drawer == nullptr) return;
    if (!g_imgui_font_warmed && BuildImGuiPass()) {
        // With no dialog open ImGuiDrawer::Draw is only the font setup: it uploads the atlas through
        // PlumeImmediateDrawer::CreateTexture (g_imgui_cmd == nullptr there) and returns before touching
        // any ImGui frame state. The size does not matter on that path.
        rex::ui::AppUIDrawContext warm(1280, 720);
        g_imgui_drawer->Draw(warm);
    }
    // Textures the app has for the overlay (not before the font atlas is up: the
    // first texture that is made marks it as done), then those a dialog asked for
    // during the last pass.
    if (g_imgui_prepare && g_imgui_font_warmed) g_imgui_prepare();
    FlushOverlayUploads();
}

// The pass itself, between the copy of the game's picture and the barrier to PRESENT. The window's
// image is writable and its framebuffer is bound. With no dialog open ImGuiDrawer::Draw returns at
// once.
void RecordOverlay(uint32_t backbuffer_w, uint32_t backbuffer_h) {
    if (g_imgui_drawer == nullptr || !BuildImGuiPass()) return;
    // The app opens and closes its dialogs here, on this thread (the game's, under g_mutex), so that
    // cannot race the Draw below. The hook must not call back into rl_plume: g_mutex is held and is
    // not recursive.
    if (g_imgui_predraw) g_imgui_predraw();
    g_imgui_cmd = g_cmd;
    g_imgui_rt_w = backbuffer_w;
    g_imgui_rt_h = backbuffer_h;
    rex::ui::AppUIDrawContext ctx(g_imgui_rt_w, g_imgui_rt_h);
    g_imgui_drawer->Draw(ctx);
    g_imgui_cmd = nullptr;
    g_bound_fb = nullptr;   // the overlay changed pipeline and bindings behind Rally's bookkeeping
    g_fb_dirty = true;
}

// The device objects of the pass go before the device does.
void OverlayShutdown() {
    g_imgui_drawer = nullptr;   // the SDK's object: merely dropped
    g_imgui_predraw = nullptr;
    g_imgui_prepare = nullptr;
    g_imgui_cmd = nullptr;
    g_imgui_pipeline.reset();
    g_imgui_layout.reset();
    g_imgui_vs_shader.reset();
    g_imgui_ps_shader.reset();
    g_imgui_smp_linear.reset();
    g_imgui_smp_nearest.reset();
    g_imgui_sampler_linear.reset();
    g_imgui_sampler_nearest.reset();
    {
        std::lock_guard<std::mutex> lock(g_imgui_pending_mutex);
        g_overlay_graveyard.clear();   // the caller already waited for both fences
    }
}

// The guest's Swap(device, front buffer texture, ...): finish the frame, copy
// the picture the game resolved into its front buffer to the window's next
// image and present it.
void SwapLocked(const PPCContext& ctx, const uint8_t* base) {
    ++g_swaps;
    g_in_tiling = false;
    if (!InitLocked() || !EnsureResources()) return;
    // With no swap chain (no window yet, or one with no size: minimised) the
    // frame is still finished and run, only not shown. Left open it would grow
    // with every frame the game made.
    OverlayBeforeAcquire();
    const bool can_present = EnsureSwapchain();
    uint32_t index = 0;
    const bool acquired = can_present && g_swapchain->acquireTexture(g_acquire_sems[g_slot].get(), &index) &&
                          index < g_backbuffer_fbs.size() && g_swapchain->getTexture(index) != nullptr;
    if (!OpenFrame()) return;
    if (acquired) {
        plume::RenderTexture* backbuffer = g_swapchain->getTexture(index);
        HostImage* front = nullptr;
        DecodedTexture front_texture;
        if (TextureObject(ctx.r4.u32, base, front_texture)) {
            auto it = g_resolved.find(front_texture.base_address);
            // (No texture: the graphics card had no room for it.)
            if (it != g_resolved.end() && it->second.texture != nullptr && it->second.format == kColorFormat) front = &it->second;
        }
        if (front != nullptr && HashFramesNow()) RecordPassDump(*front, front_texture.base_address, true);
        // The picture, as large as fits the window with its shape kept; black
        // where it is not. Its shape is the game's size made wider by the
        // picture's shape (g_aspect against the game's 16:9), not the host
        // texture's, which is within a few pixels of it (WideWidth).
        const float sw = float(g_swapchain->getWidth()), sh = float(g_swapchain->getHeight());
        rl_aspect::SetWindowSize(g_swapchain->getWidth(), g_swapchain->getHeight());
        const plume::RenderTextureBarrier to_target(backbuffer, plume::RenderTextureLayout::COLOR_WRITE);
        g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_target, 1);
        g_cmd->setFramebuffer(g_backbuffer_fbs[index].get());
        g_bound_fb = nullptr;
        g_fb_dirty = true;
        g_cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
        if (front != nullptr) {
            const float shown_w = float(front->width) * g_aspect / (16.0f / 9.0f);
            const float fit = std::min(sw / shown_w, sh / float(front->height));
            const float w = shown_w * fit, h = float(front->height) * fit;
            plume::RenderViewport viewport((sw - w) * 0.5f, (sh - h) * 0.5f, w, h);
            if (g_window_sized && std::fabs(w - float(g_wide_w)) < 1.5f && std::fabs(h - float(g_wide_h)) < 1.5f) {
                // Drawn for this window: a copy, one pixel to one.
                viewport = plume::RenderViewport(std::floor((sw - float(g_wide_w)) * 0.5f),
                                                 std::floor((sh - float(g_wide_h)) * 0.5f), float(g_wide_w),
                                                 float(g_wide_h));
            }
            const float whole[4] = {0.0f, 0.0f, 1.0f, 1.0f};
            const bool ramp = PrepareGammaRamp(rl_guest_mem::Resolve(base, ctx.r3.u32, 15280 + 1536));
            Blit(*front, g_backbuffer_fbs[index].get(), kColorFormat, viewport, whole, 1.0f, true, false, 0.0f, 0, -1,
                 ramp);
        }
        RecordOverlay(g_swapchain->getWidth(), g_swapchain->getHeight());
        const plume::RenderTextureBarrier to_present(backbuffer, plume::RenderTextureLayout::PRESENT);
        g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_present, 1);
    }
    g_cmd->end();
    g_frame_open = false;

    // The frame's texture uploads first, then the frame.
    WaitForConversions();   // the vertices the helper threads are still converting belong to this frame
    const plume::RenderCommandList* lists[2] = {g_cmd, nullptr};
    uint32_t list_count = 1;
    if (g_upload_open[g_slot]) {
        g_upload_cmds[g_slot]->end();
        g_upload_open[g_slot] = false;
        lists[0] = g_upload_cmds[g_slot].get();
        lists[1] = g_cmd;
        list_count = 2;
    }
    plume::RenderCommandSemaphore* acquire[] = {g_acquire_sems[g_slot].get()};
    plume::RenderCommandSemaphore* rendered[] = {g_render_sems[g_slot].get()};
    {
        ScopedTime t(kTimeSwapSubmit);
        if (acquired) {
            g_queue->executeCommandLists(lists, list_count, acquire, 1, rendered, 1, g_fences[g_slot].get());
        } else {
            g_queue->executeCommandLists(lists, list_count, nullptr, 0, nullptr, 0, g_fences[g_slot].get());
        }
        g_fence_pending[g_slot] = true;
    }
    // The frame is not waited for here: the GPU runs it while the game makes
    // the next one. (RL_PLUME_SYNC=1 waits, as a test; so does a frame whose
    // passes are being written out.)
    static const bool sync = std::getenv("RL_PLUME_SYNC") != nullptr;
    if (sync || !g_pass_dumps.empty()) {
        ScopedTime t(kTimeSwapWait);
        g_queue->waitForCommandFence(g_fences[g_slot].get());
        g_fence_pending[g_slot] = false;
    }
    if (acquired) {
        ScopedTime t(kTimePresent);
        g_swapchain->present(index, rendered, 1);
        ++g_presents;
    }
    WritePassDumps();

    // The next frame is recorded in the other set, once the frame that used it
    // last (the one before this) has run; what that frame kept alive can go.
    g_slot ^= 1u;
    if (g_fence_pending[g_slot]) {
        ScopedTime t(kTimeSwapWait);
        g_queue->waitForCommandFence(g_fences[g_slot].get());
        g_fence_pending[g_slot] = false;
    }
    ReadBrightness(g_slot);
    g_cmd = g_cmds[g_slot].get();
    g_physical_this_frame.clear();
    g_retired_buffers[g_slot].clear();
    g_retired_fbs[g_slot].clear();
    g_retired_sets[g_slot].clear();
    g_retired[g_slot].clear();
    g_retired_images[g_slot].clear();

    // A new internal resolution, or a new shape of the picture (the game's
    // camera takes it at its next projection, rl_aspect.cpp), takes effect
    // here, between two frames: every picture the game draws into is let go and
    // made again at the new size as the next frame asks for it. Nothing may
    // still be running against them.
    const float wanted_aspect = rl_aspect::Wanted();
    const FrameSize wanted = WantedFrame(wanted_aspect);
    if (wanted.w != g_wide_w || wanted.h != g_wide_h || wanted.window != g_window_sized || wanted_aspect != g_aspect) {
        WaitForFramesInFlight();
        for (auto& [address, image] : g_resolved) ReleaseTextureSlot(image.slot);
        for (auto& [key, view] : g_depth_views) ReleaseTextureSlot(view.image.slot);
        g_framebuffers.clear();
        g_depth_views.clear();
        g_resolved.clear();
        g_targets.clear();
        g_bound_fb = nullptr;
        g_fb_dirty = true;
        g_rec = Recorded();
        TakeFrameSize(wanted, wanted_aspect);
        ForgetMultisampledPipelines();
        TakeAntialiasing(AskedSamples());
    }
    // Antialiasing the same way, but only the pictures that have samples are let go.
    if (const uint32_t asked = AskedSamples(); asked != g_aa_asked) {
        WaitForFramesInFlight();
        DropMultisampled(true);
        TakeAntialiasing(asked);
    } else if (!g_aa_give_up.empty()) {
        const std::string why = std::exchange(g_aa_give_up, std::string());
        if (g_aa_samples > 1) {
            WaitForFramesInFlight();
            StepDownAntialiasing(why, true);
        }
    }
    // Slots given back while this set's last frame was recorded: free now, and
    // pointed at the white texel until something takes them.
    for (uint32_t slot : g_freed_texture_slots[g_slot]) {
        g_texture_set->setTexture(slot, g_default_2d.get(), plume::RenderTextureLayout::SHADER_READ);
        g_free_texture_slots.push_back(slot);
    }
    g_freed_texture_slots[g_slot].clear();
    OverlayReleaseGraveyard();
    ArenaRewind();
    // After the lists above were emptied: what this lets go may still be used
    // by the frame just sent, and waits in this set's list until it has run.
    if (g_swaps % 120 == 0) SweepKeptBuffers();
    if (g_swaps % 120 == 60) SweepTextures();
}

void Report() {
    std::string line;
    uint64_t total = 0;
    for (uint32_t i = 0; i < kOutcomeCount; ++i) {
        total += g_outcomes[i];
        if (g_outcomes[i] != 0) line += fmt::format("{}{} {}", line.empty() ? "" : ", ", g_outcomes[i], kOutcomeNames[i]);
    }
    REXLOG_WARN("rl_plume: frame {}: {} presents, {} pipelines, {} textures ({} uploads), {} targets, {} resolve "
                "destinations; draws since the last report: {} ({})",
                g_swaps, g_presents, g_pipelines.size(), g_texture_cache.size(), g_texture_uploads, g_targets.size(),
                g_resolved.size(), total, line.empty() ? "none" : line);
    std::fill(std::begin(g_outcomes), std::end(g_outcomes), 0);
    // Milliseconds a frame, on the game's thread, since the last report.
    static uint64_t last_swaps = 0;
    const double frames = double(std::max<uint64_t>(g_swaps - last_swaps, 1));
    last_swaps = g_swaps;
    std::string times;
    const double timed = double(std::max<uint64_t>(g_timed_frames, 1));
    g_timed_frames = 0;
    for (uint32_t i = 0; i < kTimedCount; ++i) times += fmt::format("{}{} {:.2f}", i == 0 ? "" : ", ", kTimedNames[i], g_ms[i] / timed);
    REXLOG_WARN("rl_plume: ms a frame: {} (\"draws\" is the whole of the seven after it); kept buffers: {} streams, "
                "{} index buffers, {} MB; textures from guest memory: {} MB; heap slots in use: {}",
                times, g_kept_streams.size(), g_kept_indices.size(), g_kept_bytes >> 20, g_texture_bytes >> 20,
                g_next_texture_slot - 1 - g_free_texture_slots.size());
    REXLOG_WARN("rl_plume: a frame's draws: {:.0f} from kept buffers, {:.0f} converting {:.0f} vertices in {:.2f} ms",
                double(g_stat_kept_draws) / frames, double(g_stat_converted_draws) / frames,
                double(g_stat_converted_vertices) / frames, g_stat_convert_ms / timed);
    if (!g_stat_converted_from.empty()) {
        std::vector<std::pair<uint32_t, ConvertedFrom>> rows(g_stat_converted_from.begin(), g_stat_converted_from.end());
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.vertices > b.second.vertices; });
        for (size_t i = 0; i < rows.size() && i < 12; ++i) {
            const ConvertedFrom& r = rows[i].second;
            REXLOG_WARN("rl_plume:   converted from {:08X} ({} KB, stride {}): {:.1f} draws, {:.0f} vertices a frame; {}",
                        rows[i].first, r.size >> 10, r.stride, double(r.draws) / frames, double(r.vertices) / frames, r.why);
        }
        REXLOG_WARN("rl_plume:   ({} buffers in all)", rows.size());
        g_stat_converted_from.clear();
    }
    g_stat_kept_draws = g_stat_converted_draws = g_stat_converted_vertices = 0;
    g_stat_convert_ms = 0.0;
    std::fill(std::begin(g_ms), std::end(g_ms), 0.0);
}

}  // namespace

void SetEnabled(bool on) {
    g_enabled.store(on, std::memory_order_release);
    if (on) REXLOG_WARN("rl_plume: the native renderer draws this run");
}

bool Enabled() { return g_enabled.load(std::memory_order_acquire); }

void SetImGuiDrawer(rex::ui::ImGuiDrawer* drawer) {
    std::lock_guard<RendererMutex> lock(g_mutex);   // not while a swap is drawing with it
    g_imgui_drawer = drawer;
    REXLOG_WARN("rl_plume: the SDK's overlay is {}", drawer != nullptr ? "attached" : "detached");
}

std::unique_ptr<rex::ui::ImmediateDrawer> CreateImmediateDrawer() { return std::make_unique<PlumeImmediateDrawer>(); }

void SetOverlayPreDraw(std::function<void()> fn) {
    std::lock_guard<RendererMutex> lock(g_mutex);
    g_imgui_predraw = std::move(fn);
}

void SetOverlayPrepare(std::function<void()> fn) {
    std::lock_guard<RendererMutex> lock(g_mutex);
    g_imgui_prepare = std::move(fn);
}

bool TryBetweenDraws(const std::function<void()>& fn) {
    std::unique_lock<RendererMutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    fn();
    return true;
}

// The set-up window's frame: daytona_recomp's PresentOverlayOnly on this
// renderer's objects. No game frame is open (the game has not started), so the
// frame's own command list and fence are free; the frame is waited for before
// returning, so the first game frame finds both as a finished frame leaves them.
// The game's picture targets are not made here: their size is decided by the
// first game frame.
bool PresentOverlayOnly() {
    std::lock_guard<RendererMutex> lock(g_mutex);
    if (!InitLocked() || g_imgui_drawer == nullptr || g_frame_open) return false;
    if (!BuildImGuiPass()) return false;
    // The font atlas and any texture the last frame's dialogs asked for, before
    // the acquire (see OverlayBeforeAcquire).
    OverlayBeforeAcquire();
    if (g_swapchain == nullptr) g_swapchain_reason = "set-up window";
    if (!EnsureSwapchain()) return false;
    uint32_t index = 0;
    if (!g_swapchain->acquireTexture(g_acquire_sems[g_slot].get(), &index) || index >= g_backbuffer_fbs.size()) {
        return false;
    }
    plume::RenderTexture* backbuffer = g_swapchain->getTexture(index);
    if (backbuffer == nullptr) return false;

    g_cmd->begin();
    const plume::RenderTextureBarrier to_target(backbuffer, plume::RenderTextureLayout::COLOR_WRITE);
    g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_target, 1);
    g_cmd->setFramebuffer(g_backbuffer_fbs[index].get());
    g_cmd->clearColor(0, plume::RenderColor(0.05f, 0.06f, 0.08f, 1.0f));
    RecordOverlay(g_swapchain->getWidth(), g_swapchain->getHeight());
    const plume::RenderTextureBarrier to_present(backbuffer, plume::RenderTextureLayout::PRESENT);
    g_cmd->barriers(plume::RenderBarrierStage::GRAPHICS, nullptr, 0, &to_present, 1);
    g_cmd->end();

    // The texture uploads first (the font atlas on the first frame), then the frame.
    const plume::RenderCommandList* lists[2] = {g_cmd, nullptr};
    uint32_t list_count = 1;
    if (g_upload_open[g_slot]) {
        g_upload_cmds[g_slot]->end();
        g_upload_open[g_slot] = false;
        lists[0] = g_upload_cmds[g_slot].get();
        lists[1] = g_cmd;
        list_count = 2;
    }
    plume::RenderCommandSemaphore* acquire[] = {g_acquire_sems[g_slot].get()};
    plume::RenderCommandSemaphore* rendered[] = {g_render_sems[g_slot].get()};
    g_queue->executeCommandLists(lists, list_count, acquire, 1, rendered, 1, g_fences[g_slot].get());
    g_queue->waitForCommandFence(g_fences[g_slot].get());
    g_fence_pending[g_slot] = false;
    g_swapchain->present(index, rendered, 1);
    // What the uploads kept alive can go: the frame has run. And the next one takes
    // its vertices' space from the start again, as after a game frame (SwapLocked).
    g_retired_buffers[g_slot].clear();
    ArenaRewind();
    return true;
}

void SetVsync(bool on) { g_vsync_request.store(on); }
bool Vsync() { return TearFreePresent(); }
VsyncGives WhatVsyncGives() {
    const VsyncGives gives = g_vsync_gives.load(std::memory_order_relaxed);
    // Just switched, and not taken up yet: nothing is known about the new choice.
    const bool on = gives == VsyncGives::kOnMayTear || gives == VsyncGives::kOnWaiting;
    return on == Vsync() ? gives : VsyncGives::kWhatItSays;
}
void WindowIsOn(uint64_t screen) {
    static std::atomic<uint64_t> last{0};
    if (screen != 0) {
        const uint64_t before = last.exchange(screen);
        if (before != 0 && before != screen) g_screen_changed.store(true, std::memory_order_relaxed);
    }
    // RL_TEST_OTHER_SCREEN=<seconds>, for a check with one screen: that long after
    // the first call the window counts as moved to another, which offers every
    // present mode (RL_TEST_NO_IMMEDIATE stands for the first one).
    static const char* const test = std::getenv("RL_TEST_OTHER_SCREEN");
    if (test == nullptr) return;
    static const auto first = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - first >= std::chrono::seconds(std::atoi(test)) &&
        !g_test_screen_moved.exchange(true)) {
        g_screen_changed.store(true, std::memory_order_relaxed);
        REXLOG_WARN("RL_TEST_OTHER_SCREEN: as if the window were on another screen");
    }
}
void WindowPixels(uint32_t& width, uint32_t& height) {
    width = g_window_w_shown.load();
    height = g_window_h_shown.load();
}

void SetShaderFileFolder(const std::filesystem::path& folder) {
    std::lock_guard<std::mutex> lock(g_shaders_mutex);
    g_shader_folder = folder;
}

bool ShaderBuildProgress(uint32_t& done, uint32_t& total) {
    std::lock_guard<std::mutex> lock(g_shaders_mutex);
    if (g_build_queue.empty() && g_building.empty()) return false;
    total = g_build_total;
    // Finished either way: built, or given up on (those are not retried).
    const size_t left = g_build_queue.size() + g_building.size();
    done = total > left ? uint32_t(total - left) : 0;
    return true;
}

void ShaderCreated(uint64_t hash, const uint8_t* container, size_t size) {
    if (!Enabled() || container == nullptr || size == 0) return;
    std::lock_guard<std::mutex> lock(g_shaders_mutex);
    if (g_containers.find(hash) == g_containers.end()) g_containers[hash].assign(container, container + size);
    QueueIfNeededLocked(hash);
}

void SetAnisotropicFiltering(int level) { g_aniso_request.store(level); }
void SetAntialiasing(uint32_t samples) { g_aa_request.store(samples); }
uint32_t AntialiasingSteppedDownTo() {
    const uint32_t outcome = g_aa_outcome.load(), asked = outcome / 16, in_use = outcome % 16;
    return asked == g_aa_request.load() && in_use < asked ? in_use : 0;
}
void SetGammaRamp(bool on) { g_gamma_ramp_request.store(on); }
void SetInternalResolutionScale(int scale) { g_scale_request.store(scale); }
void InternalSize(uint32_t& width, uint32_t& height) {
    width = g_wide_w;
    height = g_wide_h;
}

void SetHostWindow(void* native_handle) {
#ifdef _WIN32
    std::lock_guard<RendererMutex> lock(g_mutex);
    // Never swap a handle out from under a live swap chain.
    if (native_handle == nullptr || g_window != nullptr) return;
    g_window = static_cast<HWND>(native_handle);
    REXLOG_WARN("rl_plume: presenting into the application's window");
#else
    (void)native_handle;
#endif
}

// RL_PACING_LOG=1: at some Swaps, under either renderer, say what the game's
// own frame pacing holds: the presentation interval it asked for (device
// +13872), its count of vblanks (+16824), and the vblank the last frame was
// due at (+16832). Its interrupt handlers keep these; a frame is let through
// when the count reaches "due", which each frame moves on by the interval.
void PacingLog(size_t index, const PPCContext& ctx, const uint8_t* base) {
    static const bool on = std::getenv("RL_PACING_LOG") != nullptr;
    if (!on) return;
    static const int swap = rl_d3d9_trace::IndexOfName("D3DDevice_Swap");
    static const int interval = rl_d3d9_trace::IndexOfName("D3DDevice_SetRenderState_PresentInterval");
    if (static_cast<int>(index) == interval) {
        REXLOG_WARN("rl_plume: pacing: the game sets presentation interval {:X}", ctx.r4.u32);
        return;
    }
    if (static_cast<int>(index) != swap) return;
    static std::atomic<uint64_t> swaps{0};
    static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    const uint64_t n = ++swaps;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    if (n % 300 >= 8) return;
    const uint8_t* device = rl_guest_mem::Resolve(base, ctx.r3.u32, 17000);
    if (device == nullptr) return;
    REXLOG_WARN("rl_plume: pacing: swap {} after {:.1f} ms: interval {:X}, vblanks {}, due {}, +16852 {:08X}, +12156 {:08X}",
                n, ms, LoadBE32(device + 13872), LoadBE32(device + 16824), LoadBE32(device + 16832),
                LoadBE32(device + 16852), LoadBE32(device + 12156));
}

void Pre(size_t index, const PPCContext& ctx, const uint8_t* base) {
    PacingLog(index, ctx, base);
    static const int interval_setter = rl_d3d9_trace::IndexOfName("D3DDevice_SetRenderState_PresentInterval");
    if (static_cast<int>(index) == interval_setter) {
        rl_frame_rate::GameSetsInterval(ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
    }
    if (!Enabled()) return;
    const Indices& x = Idx();
    const int i = static_cast<int>(index);
    if (i == x.create_decl) {
        ReadDeclElements(ctx.r3.u32, base);
        return;
    }
    if (i == x.direct_f4) {
        // (device, pixel shader?, start register, count) -> the place the game fills
        t_direct.pixel = ctx.r4.u32;
        t_direct.start = ctx.r5.u32;
        t_direct.count = ctx.r6.u32;
        return;
    }
    if (i != x.swap && i != x.draw_up && i != x.draw && i != x.draw_indexed && i != x.clear_f && i != x.resolve &&
        i != x.begin_tiling && i != x.end_tiling && i != x.vs_float && i != x.ps_float && i != x.vb_lock) {
        return;
    }
    std::lock_guard<RendererMutex> lock(g_mutex);
    if (i == x.vb_lock) {
        NoteVertexBufferLock(ctx.r3.u32, base);
    } else if (i == x.vs_float || i == x.ps_float) {
        // (device, start register, data, count): these registers are the device's again.
        ForgetDirect(i == x.ps_float ? 1u : 0u, ctx.r4.u32, ctx.r6.u32);
    } else if (i == x.draw_up || i == x.draw || i == x.draw_indexed) {
        DrawCall call;
        call.primitive = ctx.r4.u32;
        if (i == x.draw_up) {
            // (device, type, vertex count, vertex data, stride)
            call.vertex_count = ctx.r5.u32;
            call.up_data = ctx.r6.u32;
            call.up_stride = ctx.r7.u32;
            if (!GuestPtr(call.up_data) || call.up_stride == 0 || call.up_stride > 256) call.vertex_count = 0;
        } else if (i == x.draw) {
            // (device, type, start vertex, vertex count)
            call.first_vertex = ctx.r5.u32;
            call.vertex_count = ctx.r6.u32;
        } else {
            // (device, type, base vertex, start index, index count)
            call.indexed = true;
            call.base_vertex = ctx.r5.s32;
            call.start_index = ctx.r6.u32;
            call.index_count = ctx.r7.u32;
        }
        g_outcomes[Draw(ctx, base, call)] += 1;
    } else if (i == x.clear_f) {
        ClearF(ctx, base);
    } else if (i == x.resolve) {
        Resolve(ctx, base);
    } else if (i == x.begin_tiling) {
        BeginTiling(ctx, base);
    } else if (i == x.end_tiling) {
        g_in_tiling = false;
    } else if (i == x.swap) {
        // The frame rate setting: the library's Swap, which runs after this,
        // waits for the presentation interval the device holds.
        rl_profile::OnFrameThread();
        // RL_GAMMA_LOG=1: some entries of the gamma ramp the device holds.
        static const bool gamma_log = std::getenv("RL_GAMMA_LOG") != nullptr;
        if (gamma_log && (g_swaps % 1500) == 100) {
            if (const uint8_t* ramp = rl_guest_mem::Resolve(base, ctx.r3.u32 + 15280, 1536)) {
                std::string text;
                for (uint32_t block = 0; block < 3; ++block) {
                    text += fmt::format(" | block {}:", block);
                    for (uint32_t i : {0u, 1u, 2u, 32u, 64u, 96u, 128u, 160u, 192u, 224u, 254u, 255u}) {
                        const uint8_t* e = ramp + block * 512 + i * 2;
                        text += fmt::format(" {}={:04X}", i, uint32_t(e[0]) << 8 | e[1]);
                    }
                }
                REXLOG_WARN("rl_plume: gamma ramp at swap {}:{}", g_swaps, text);
            }
        }
        rl_frame_rate::BeforeSwap(
            const_cast<uint8_t*>(rl_guest_mem::Resolve(base, ctx.r3.u32, 13880)));
        SwapLocked(ctx, base);
        if (g_timing_now) ++g_timed_frames;
        if (g_swaps == 1 || g_swaps % 300 == 0) Report();
        static const bool time_all = std::getenv("RL_PLUME_TIME_ALL") != nullptr;
        g_timing_now = time_all || (g_swaps % 32) == 0;
        rl_guest_mem::NewFrame();
    }
}

// The library's "send these constant blocks" routine (device, blocks, first
// register: 0x4000 vertex / 0x4400 pixel, data), for the places that send them
// outside the draws seen here.
void ConstantsSent(const PPCContext& ctx, const uint8_t* base) {
    if (!Enabled()) return;
    std::lock_guard<RendererMutex> lock(g_mutex);
    TakeDirectRuns(base);
    DeviceConstantsSent(ctx.r5.u32 == 0x4400 ? 1u : 0u, ctx.r4.u64);
}

void Post(size_t index, const PPCContext& ctx, const uint8_t* /*base*/) {
    if (!Enabled()) return;
    if (static_cast<int>(index) == Idx().direct_f4) {
        if (!GuestPtr(ctx.r3.u32)) return;
        std::lock_guard<RendererMutex> lock(g_mutex);
        t_direct.address = ctx.r3.u32;
        if (g_direct_pending.size() < 8192) g_direct_pending.push_back(t_direct);
        return;
    }
    if (static_cast<int>(index) != Idx().create_decl) return;
    if (!t_pending_decl_valid) return;
    t_pending_decl_valid = false;
    if (ctx.r3.u32 == 0) return;
    std::lock_guard<RendererMutex> lock(g_mutex);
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

void QueryBegun(uint32_t query, const float region[4]) {
    if (query >= kQueries || !CountsBrightness()) return;
    std::lock_guard<RendererMutex> lock(g_mutex);
    g_query_begun = query;
    std::copy(region, region + 4, g_query_region);
    g_query_counts[query] = QueryCount();
}

QueryAnswer AnswerOf(uint32_t query, uint32_t& pixels) {
    if (query >= kQueries || !CountsBrightness()) return QueryAnswer::kNotCounted;
    std::lock_guard<RendererMutex> lock(g_mutex);
    pixels = g_query_counts[query].pixels;
    return g_query_counts[query].answer;
}

void Shutdown() {
    StopShaderBuilders();   // before the lock: a draw may be waiting for one of them while holding it
    StopConversions();
    std::lock_guard<RendererMutex> lock(g_mutex);
    for (uint32_t i = 0; i < 2; ++i) {
        if (g_queue != nullptr && g_fence_pending[i]) g_queue->waitForCommandFence(g_fences[i].get());
        g_fence_pending[i] = false;
    }
    g_kept_streams.clear();
    g_kept_indices.clear();
    g_pipelines.clear();
    g_layouts.clear();
    g_host_shaders.clear();
    g_framebuffers.clear();
    g_targets.clear();
    g_resolved.clear();
    for (uint32_t i = 0; i < 2; ++i) {
        g_retired_buffers[i].clear();
        g_retired_fbs[i].clear();
        g_retired_sets[i].clear();
        g_retired[i].clear();
        g_retired_images[i].clear();
        g_arena_slots[i].clear();
        g_fences[i].reset();
        g_cmds[i].reset();
    }
    g_cmd = nullptr;
    g_blit_pipelines.clear();
    g_blit_point_set.reset();
    g_blit_linear_set.reset();
    g_blit_point.reset();
    g_blit_linear.reset();
    g_blit_layout.reset();
    g_blit_vs.reset();
    g_blit_ps.reset();
    g_blit_ps_depth_bytes.reset();
    g_blit_ps_ramp.reset();
    g_blit_ps_one_sample.reset();
    g_ramp_set.reset();
    g_ramp_texture.reset();
    g_brightness_picture = HostImage();
    for (BrightnessFrame& frame : g_brightness_frames) frame = BrightnessFrame();
    g_depth_views.clear();
    g_texture_cache.clear();
    g_texture3d_cache.clear();
    g_cube_cache.clear();
    g_default_cube_view.reset();
    g_default_2d.reset();
    g_default_3d.reset();
    g_default_cube.reset();
    g_samplers.clear();
    g_texture_set.reset();
    g_texture3d_set.reset();
    g_cube_set.reset();
    g_sampler_set.reset();
    g_pipeline_layout.reset();
    g_backbuffer_fbs.clear();
    g_swapchain.reset();
    for (uint32_t i = 0; i < 2; ++i) {
        g_acquire_sems[i].reset();
        g_render_sems[i].reset();
    }
    g_upload_fence.reset();
    g_upload_cmd.reset();
    for (auto& list : g_upload_cmds) list.reset();
    g_queue.reset();
    OverlayShutdown();
    g_device.reset();
    g_interface.reset();
}

}  // namespace rl_plume
