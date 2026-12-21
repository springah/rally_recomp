// Offsets into the game's D3D device structure: the library's own copy of the
// GPU registers and of what is currently set. XDK 20500's layout, read out of
// this game's flush code (projects/_tools/rally_d3d9_sigscan/RALLY_DEVICE_SHADOW.md)
// and checked against the hooks at run time (see rl_shadow.cpp).

#pragma once

#include <cstdint>

namespace rl_device {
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
constexpr uint32_t kVsFloatConstants = 1920;     // + 16 * register: 256 float4, big-endian
constexpr uint32_t kPsFloatConstants = 6016;     // + 16 * register: 256 float4, big-endian
}  // namespace rl_device
