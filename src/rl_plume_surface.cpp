// Plume's swap chains, seen as what they are. A file of its own, because plume's own
// headers bring the whole of Vulkan and D3D12 with them. (daytona_recomp's
// dt_plume_surface.cpp.)

#include "rl_plume_surface.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "plume_vulkan.h"
#if defined(_WIN32) && defined(RECOMP_TEST_HOOKS)
#include "plume_d3d12.h"
#endif

namespace rl_plume {

bool HasSurface(const plume::RenderSwapChain& vulkan_chain) {
    // The constructor gives up half-way and says so on stderr only: without a
    // surface, or with one that this device cannot show anything on (then it never
    // got to choosing a format).
    const auto& chain = static_cast<const plume::VulkanSwapChain&>(vulkan_chain);
    return chain.surface != VK_NULL_HANDLE && chain.pickedSurfaceFormat.format != VK_FORMAT_UNDEFINED;
}

#ifdef RECOMP_TEST_HOOKS
namespace {
// Stands in front of a function that is called through a pointer, and answers with an
// error of its own as long as there is one left. One for each function.
template <typename F>
struct Refusing;
template <typename R, typename... Args>
struct Refusing<R(VKAPI_PTR*)(Args...)> {
    using F = R(VKAPI_PTR*)(Args...);
    static inline F real = nullptr;
    static inline R answer{};
    static inline int left = 0;
    static VKAPI_ATTR R VKAPI_CALL Make(Args... args) {
        if (left <= 0) return real(args...);
        --left;
        return answer;
    }
    static void PutInFrontOf(F& pointer, R with, int times) {
        real = pointer;
        answer = with;
        left = times;
        pointer = &Make;
    }
};

// Volk keeps Vulkan's functions in pointers.
#if defined(_WIN32)
auto& g_make = vkCreateWin32SurfaceKHR;
#elif defined(__linux__)
auto& g_make = vkCreateXlibSurfaceKHR;
#endif

template <typename F, typename R>
void Refuse(F& pointer, R with, int times) {
    Refusing<F>::PutInFrontOf(pointer, with, times);
}

#if defined(_WIN32)
// D3D12's are methods of DXGI's objects, in one table for each class.
template <typename F>
void RefuseMethod(void* object, size_t index, int times) {
    F* const slot = reinterpret_cast<F*>(*static_cast<void***>(object) + index);
    DWORD before = 0;
    if (!VirtualProtect(slot, sizeof(F), PAGE_READWRITE, &before)) return;
    Refuse(*slot, E_ACCESSDENIED, times);
    VirtualProtect(slot, sizeof(F), before, &before);
}
using CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                          IDXGISwapChain1**);
constexpr size_t kCreateSwapChainForHwnd = 15;   // in IDXGIFactory2
using ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
constexpr size_t kResizeBuffers = 13;   // in IDXGISwapChain
#endif
}  // namespace

void TestRefuseSurfaces(const char* reason, bool d3d12) {
    static const char* const test = std::getenv("RL_TEST_NO_SURFACE");
    if (test == nullptr) return;
    static bool done = false;
    const char* const when = std::strchr(test, ':');
    if (done || when == nullptr || std::strstr(reason, when + 1) == nullptr) return;
    done = true;
    const int times = std::atoi(test);
    if (!d3d12) return Refuse(g_make, VK_ERROR_NATIVE_WINDOW_IN_USE_KHR, times);
#if defined(_WIN32)
    IDXGIFactory4* factory = nullptr;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return;
    RefuseMethod<CreateSwapChainForHwnd>(factory, kCreateSwapChainForHwnd, times);
    factory->Release();
#endif
}

void TestRefuseResize(const plume::RenderSwapChain& chain, bool d3d12) {
    static const char* const test = std::getenv("RL_TEST_NO_RESIZE");
    static bool done = false;
    if (test == nullptr || done) return;
    done = true;
    const int times = std::atoi(test);
    if (!d3d12) return Refuse(vkCreateSwapchainKHR, VK_ERROR_OUT_OF_DATE_KHR, times);
#if defined(_WIN32)
    RefuseMethod<ResizeBuffers>(static_cast<const plume::D3D12SwapChain&>(chain).d3d, kResizeBuffers, times);
#endif
}
#endif   // RECOMP_TEST_HOOKS

}  // namespace rl_plume
