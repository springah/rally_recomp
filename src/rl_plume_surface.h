// Whether plume's Vulkan swap chain has a window surface at all (daytona_recomp's
// dt_plume_surface.h).
#pragma once

namespace plume {
struct RenderSwapChain;
}

namespace rl_plume {

// Vulkan only: whether a new swap chain got a surface it can show pictures on. Plume
// hands out the object either way, and resize() on one without asks the driver about
// surface 0, which faults.
bool HasSurface(const plume::RenderSwapChain& vulkan_chain);

// RL_TEST_NO_SURFACE=<n>:<word>, for a check: from the first swap chain on whose
// reason in the log has the word in it ("first frame", "V-Sync changed", "another
// screen", "set-up window"), the next n surfaces are refused. Vulkan only.
void TestRefuseSurfaces(const char* reason);

}  // namespace rl_plume
