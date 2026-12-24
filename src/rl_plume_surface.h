// Whether plume's Vulkan swap chain has a window surface at all, and the test switches
// that refuse the window a swap chain (daytona_recomp's dt_plume_surface.h).
#pragma once

namespace plume {
struct RenderSwapChain;
}

namespace rl_plume {

// Vulkan only: whether a new swap chain got a surface it can show pictures on. Plume
// hands out the object either way, and resize() on one without asks the driver about
// surface 0, which faults. (A D3D12 one that could not be created says that it is
// empty, and stays so.)
bool HasSurface(const plume::RenderSwapChain& vulkan_chain);

// The two below only do something in a build with -DRECOMP_TEST_HOOKS=ON: they put a
// function of their own in front of the system's, which has no place in a release.

// RL_TEST_NO_SURFACE=<n>:<word>, for a check: from the first swap chain on whose
// reason in the log has the word in it ("first frame", "V-Sync changed", "another
// screen", "set-up window", "resize failed"), the next n are refused: the surface on
// Vulkan, the swap chain itself on D3D12.
#ifdef RECOMP_TEST_HOOKS
void TestRefuseSurfaces(const char* reason, bool d3d12);
#else
inline void TestRefuseSurfaces(const char*, bool) {}
#endif

// RL_TEST_NO_RESIZE=<n>, for a check: from here on the next n resizes fail.
#ifdef RECOMP_TEST_HOOKS
void TestRefuseResize(const plume::RenderSwapChain& chain, bool d3d12);
#else
inline void TestRefuseResize(const plume::RenderSwapChain&, bool) {}
#endif

}  // namespace rl_plume
