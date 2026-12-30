// The native renderer (the default; --gpu_plugin=xenos for the emulated one).
//
// Driven by the game's own D3D9 calls through the hooks in rl_d3d9_trace.cpp,
// with the state read from the D3D device structure (see rl_shadow.cpp and
// docs/NOTES_native_renderer_plan.md). The GPU plugin (src/gpu_plume) keeps the
// game running and draws nothing; everything on the screen comes from here.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>

struct PPCContext;
namespace rex::ui {
class ImGuiDrawer;
class ImmediateDrawer;
}  // namespace rex::ui

namespace rl_plume {

// Whether the native renderer draws this run. Set once, before the game starts.
void SetEnabled(bool on);
bool Enabled();

// The application's window, to present into. Windows only for now.
void SetHostWindow(void* native_handle);
// [Display] vsync: present without tearing. Any thread, at any time: a change is
// taken up between two pictures.
void SetVsync(bool on);
// What is asked for now (RL_PLUME_VSYNC has the last word).
bool Vsync();
// What the setting comes to where the display does not offer what it stands for
// (Vulkan): the nearest there is. Off, no present that tears (gamescope, for one):
// one that does not wait (mailbox), else the one that does (FIFO). On, no tear-free
// present that does not wait: one that may tear, and only without that FIFO.
enum class VsyncGives { kWhatItSays, kOffNoTearing, kOffWaiting, kOnMayTear, kOnWaiting };
VsyncGives WhatVsyncGives();
// Which screen the window is on, asked for now and then on the window's thread
// (0 = not known). When it is another one than before, the present mode is chosen
// again for it (Vulkan), and WhatVsyncGives says what that came to.
void WindowIsOn(uint64_t screen);
// The window as the swap chain has it, in pixels (0x0 before there is one).
void WindowPixels(uint32_t& width, uint32_t& height);

// How many times the game's own size each way the picture is drawn at: 1 to 6,
// or 0 for the window's own size, pixel for pixel, following the window.
// Takes effect at the next frame.
void SetInternalResolutionScale(int scale);

// [Graphics] antialiasing: 1 (off, the default), 2, 4 or 8 samples a pixel where the game
// itself asks the console for multisampling: the 3D picture, not the HUD. Takes effect at
// the next frame. What the graphics card cannot make is stepped down.
void SetAntialiasing(uint32_t samples);
// The samples in use, when they are fewer than what SetAntialiasing asked for (1: none); 0 =
// as asked, or not found out yet: that takes a picture. Any thread.
uint32_t AntialiasingSteppedDownTo();

// Anisotropic filtering: -1 what the game asks for, 0 none, else 2 to 16 for
// every filtered texture with mip levels. Read when the renderer starts.
void SetAnisotropicFiltering(int level);

// [Graphics] gamma_ramp: whether the last copy into the window goes through the
// console's display gamma ramp. On by default. Takes effect at the next frame.
void SetGammaRamp(bool on);

// The game made a shader from this container (any thread). One that
// rally_shaders.bin does not have is translated and compiled on the renderer's
// builder threads, if the shader compiler is beside the executable.
void ShaderCreated(uint64_t hash, const uint8_t* container, size_t size);
// The size the game's 1280x720 frame is drawn at now: the internal resolution's
// lines, and as wide as the picture's shape (rl_aspect) asks for.
void InternalSize(uint32_t& width, uint32_t& height);

// Where rally_shaders.bin is kept: the cache folder ([Storage] cache_path). Made
// when it is first written. Set before the game starts. When it has no file, one
// beside the executable is read instead, and new work is written here.
void SetShaderFileFolder(const std::filesystem::path& folder);

// While shaders are being built: true, with how many of this batch are done and
// how many it has. False when none are waiting. Takes only the shader builders'
// lock, so the overlay hook (SetOverlayPreDraw) may call it.
bool ShaderBuildProgress(uint32_t& done, uint32_t& total);

// Called for every hooked D3D entry point, before and after the game's own code.
void Pre(size_t index, const PPCContext& ctx, const uint8_t* base);
void Post(size_t index, const PPCContext& ctx, const uint8_t* base);
// At the entry of the library routine that sends constant blocks to the GPU.
void ConstantsSent(const PPCContext& ctx, const uint8_t* base);

// The game's occlusion queries (rl_brightness.cpp). One was begun: its number, and the part
// of the picture (x, y, width, height, each 0 to 1) that the view being drawn covers.
void QueryBegun(uint32_t query, const float region[4]);
// How many pixels passed in the brightness measurement a query was begun for. Any other
// query, and one the renderer has no count for, is not counted: the answer it has stays.
// The count comes two pictures after the draw.
enum class QueryAnswer { kNotCounted, kNotYet, kCounted };
QueryAnswer AnswerOf(uint32_t query, uint32_t& pixels);

// The SDK's overlay (the F4 settings screen and other dialogs). The GPU plugin
// declines presentation, so the SDK makes no drawer of its own: the app makes
// an ImGuiDrawer, gives it the back end made here, and hands it over. The hook
// runs on the game's thread inside every swap, just before the overlay is
// drawn: the place to open and close dialogs. It must not call back in here.
void SetImGuiDrawer(rex::ui::ImGuiDrawer* drawer);
std::unique_ptr<rex::ui::ImmediateDrawer> CreateImmediateDrawer();
void SetOverlayPreDraw(std::function<void()> fn);
// Runs on the game's thread at every swap OUTSIDE the overlay's pass, before the
// window's next image is acquired: the place to make textures for the overlay
// (the hook above and a dialog's OnDraw are where they must not be made). What it
// does when there is nothing to do must cost nothing. No ImGui calls.
void SetOverlayPrepare(std::function<void()> fn);
// Runs `fn` while the renderer draws nothing, or answers false at once when it is
// busy. It never waits: the UI thread must not wait for a present into its own
// window. For the UI thread to change what the overlay consists of.
bool TryBetweenDraws(const std::function<void()>& fn);

// One frame of the overlay alone on a cleared window, for the time before the
// game runs: the set-up window (src/launcher) is an overlay dialog, and with no
// game there is no Swap to draw it on. Brings the device, the queue and the
// swap chain up if they are not (SetHostWindow and SetImGuiDrawer first).
// daytona_recomp's dt_plume::PresentOverlayOnly. Call it from one thread at a
// time (the UI thread) and stop before the game starts. False when nothing
// could be shown (no window size yet, no drawer).
bool PresentOverlayOnly();

void Shutdown();

}  // namespace rl_plume
