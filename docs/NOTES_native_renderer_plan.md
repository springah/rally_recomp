# Plan: a native renderer for SEGA Rally Online Arcade

Written 2026-12-21, from the first day's measurements. Nothing in here is built
yet. Numbers marked "measured" come from this repository's own trace
(`RL_TRACE_D3D9=1`, `src/rl_d3d9_trace.cpp`); the rest is reading or estimate
and says so.

## Where we stand

- The game runs on the SDK's emulated GPU (`rexgpu-xenos`): title, menus, a
  played race on the Tropical stage, the attract demos. That renderer is the
  reference picture for everything below and is not the product.
- Every D3D entry point the game calls is named (173 of 176 in the trace table,
  127 seen firing; names from an object-order alignment against XDK 20500 and
  20209 `d3d9.lib`, validated five ways). The game's D3D device structure has
  XDK 20500's offsets, the same as Daytona's.
- All 1,150 distinct shaders translate and compile with a patched XenosRecomp
  (three fixes: the vertex point-size export, pixel shader bool constant
  addresses, and exec blocks gated by a bool constant).
- The native renderer has its first pictures (`--gpu_plugin=plume`,
  `src/rl_plume.cpp`): the legal screen, the title and the menus' backgrounds
  and panels, drawn through plume on D3D12 from the game's own D3D calls with
  no emulated GPU running. The title matches the emulated renderer's picture.
  Menu text and everything in a race are still missing; see "Order of work".

## What the game asks of a renderer (measured, one race on Tropical, 7,200 frames)

| | per frame |
|---|---|
| Presents | 30 a second |
| `DrawIndexedVertices` | about 1,950 (triangle strips 3 : 1 over triangle lists) |
| `DrawVerticesUP` (immediate mode) | about 22 (strips, fans, rectangle lists) |
| `SetTexture` | about 2,230 |
| `SetStreamSource` / `SetIndices` | about 1,740 / 1,690 |
| `SetVertexShaderConstantFN` / `...B` (bool) | about 1,760 / 930 |
| `SetPixelShaderConstantFN` | about 680 |
| `GpuBeginShaderConstantF4` (constants written straight to the ring) | about 630 |
| `SetVertexShader` / `SetPixelShader` | about 420 / 226 |
| Render target changes / resolves | about 23 / 26 |
| Occlusion queries issued | 3 to 4 |

Shaders: 1,056 are created at start-up (390 vertex, 666 pixel), nearly the
whole library; **68 vertex and 73 pixel shaders (96 pairs) were drawn with** in
menus plus that race, 78 / 91 / 114 in the title and first attract demo. Other
stages, cars, weather and split screen will add to that; the count for the
whole game is not known.

Vertex declarations set: 27. Distinct textures set: 366.

Texture formats seen: DXT1 and DXT4/5 (almost everything), 8-bit, 8888, 16_16,
24_8 (the resolved depth buffer), 2_10_10_10 as 16_16_16_16, and one 16x16x16
8888 volume texture (colour grading). No cube map was set in that run.

Render targets seen:

| Target | Use (my reading, not verified) |
|---|---|
| 1280x256, 8888, 4x MSAA, with depth | the main scene, drawn in three tiles (predicated tiling) |
| 1280x736 and 1280x720, 8888 | post-processing passes |
| 1280x736, 16_16, with depth | velocity or depth for motion blur |
| 912x928, 16_16, with depth | shadow maps (resolved to 912x912) |
| 512x512, 8888, with depth | a reflection or environment pass |
| 640x360, 320x192, 160x96, 8888 | the bloom / blur chain |
| 384x256 2_10_10_10, 768x512 8888 | rare (18 times in the run) |

Other features in use: alpha test, alpha-to-mask, cull mode, stencil, depth
bias, scissor, `SetShaderGPRAllocation`, a gamma ramp at start-up,
`D3DVertexBuffer_Lock` / `Unlock` every frame (dynamic geometry: track
deformation, particles), `CreateSurface` once a frame, and the
`XMicrocodeBuilder` family at start-up (the game builds or patches some shader
microcode itself; 11 small pixel shaders exist only at run time).

Not used: memexport, command-buffer recording, Z-pass, tessellation,
`DrawIndexedVerticesUP`, plain `Clear` (only `ClearF`), `Present` (only `Swap`).

## How the game builds a frame (measured: `RL_DUMP_FRAME`, a race on Tropical)

One frame is about 21 passes and 1,980 draws. In order:

| Pass | Target | Draws | Ends in |
|---|---|---|---|
| Environment map | 512x512 8888 + depth | about 400 | resolve to a 512x512 texture, then two 1-draw blur passes |
| Shadow map | 912x928 16_16 + depth | about 100 | resolve to a 912x912 16_16 texture, then two 1-draw filter passes |
| Second 512x512 pass | 512x512 8888 + depth | about 36 | resolve to a 512x512 texture |
| Main scene | 1280x256 8888, 4x MSAA, + depth | about 1,400 | see below |
| Post-processing | 1280x736, 640x360, 320x192, 160x96, no depth | 1 or 2 each, about 13 passes | a resolve each; the last one is the 1280x720 front buffer given to `Swap` |

The main scene is one `BeginTiling` bracket with three tiles (rows 0-240,
240-480, 480-720). The game issues each draw once; the library replays them per
tile. At the end it resolves each tile twice, under `SetPredication`: depth to a
1280x720 24_8 texture (flags 0x14) and colour to a 1280x720 8888 texture. For a
native renderer that is one 1280x720 multisampled pass and two resolves; the
tiling and predication calls only need the right answers.

A typical scene draw: a triangle strip of a few dozen indices, one vertex stream
(36-byte vertices) from a buffer in physical memory, 16-bit indices, ten
textures bound (DXT1 and DXT5 maps, the shadow map, an 8-bit texture), cull,
depth test and write on, no blending.

The menus (frame 1500 of the same run) use the same structure with almost no
geometry: 50 draws in 26 passes, nearly all full-screen passes.

Vertex shader constants also arrive through `GpuBeginShaderConstantF4`, about
630 times a frame: the game gets a pointer into the command stream and writes
the values itself, so a hook sees the register range but not the data.

Shader variants: the translator marks all 666 pixel shaders as needing an
alpha-test variant and 262 of the 390 vertex shaders as needing a packed-normal
variant, so up to two compiled forms of each. One form of everything is about
6 MB of DXIL or 3 MB of SPIR-V.

## Read state from the device structure, not from setter hooks

The device structure is the library's shadow of the GPU registers, and the map
of it for this game is complete (`projects/_tools/rally_d3d9_sigscan/
RALLY_DEVICE_SHADOW.md`: every render-state register, the texture and vertex
fetch constants, the float, bool and loop constants, the current objects; XDK
20500's offsets, read out of this game's own flush code). Three findings from
checking it against the running game:

- **Setter hooks are incomplete.** The XDK header inlines some render-state
  setters, so the game writes those device words with no call. Measured: the
  alpha function a hook last saw was "always" while the device held "greater or
  equal" with reference 0.5 on every draw of the frame. The device is what gets
  flushed, so it is the truth.
- **Addresses in the device's fetch constants are physical.** A texture object
  holds the address as the game mapped it; the device holds the physical page,
  which for memory in the 0xE0000000 view is one page higher.
- **The direct constant path bypasses the shadow.** `GpuBeginShaderConstantF4`
  writes a constant packet straight into the command stream and returns the
  address of its payload; the device structure is not updated. The renderer
  records (pixel or vertex, start, count, address) at the call and reads the
  bytes at the next draw, in call order with the ordinary constant setters.

## What can be reused from daytona_recomp

- **The GPU plugin** (`src/gpu_plume/plugin.cpp` there): vblank tick, interrupt
  dispatch, the register window and the PM4 ring drain that keep the game
  running with no emulated GPU. Daytona's notes call it game-agnostic. It needs
  the occlusion-query and tiling events checked against this game.
- **The plume layer and platform glue** in `dt_plume.cpp`: device and swapchain
  for D3D12 and Vulkan, the frame ring, the upload arena, the present blit, the
  ImGui overlay pass, the bindless texture slots.
- **The method**: hook the D3D API, shadow the state, take draws from the
  hooks, compare every step against the emulated renderer.

What does **not** carry over: Daytona's draw path. It was written around 9
shaders and one draw call. It reads three texture formats (8888, 8_8, 8_A), has
no guest index buffers, and leaves stencil, cull and alpha test unwired. This
game needs a general path for all of those.

That is the "plume core" split already planned in Daytona's
`docs/NOTES_plume_core_plan.md` (shared core library + per-game adapter). This
game is a second, much more demanding consumer, so the core should be extracted
with this game's needs in view, not Daytona's alone.

## Order of work

Each step is checked against the emulated renderer before the next starts.

1. **State shadow.** *Done as a record and a dump (`src/rl_shadow.cpp`,
   `RL_DUMP_FRAME`): the objects from the hooks, the registers, sampler modes
   and bool constants from the device structure. Checked on 1,980 draws of a
   race frame: shaders, declaration, index buffer, targets, stream and stride,
   depth state, colour mask and blend agree between hooks and device on every
   draw. Still to add: reading the float constants (device structure for the
   ones set through functions, the command stream for the direct ones).* Turn
   the trace hooks into a per-draw state record: shaders,
   declaration, streams, indices, textures and samplers, constants (float and
   bool, including the direct ring writes), render states, targets, viewport,
   scissor. Sampler address modes and blend state are not set through named
   functions, so they are read from the device structure (XDK 20500 offsets,
   Daytona's table as the start). Check: a text dump of one frame's draws.
2. **Shaders at set-up.** *Done for development: `scripts/build_shader_cache.py`
   translates the containers a run dumps and writes `rally_shaders.bin` beside
   the executable (all 1,056 the game creates at start: SPIR-V, and one DXIL
   per value of each shader's switches, 1,984 in all, 22.8 MB), keyed by the
   container hash. The file is made from the game's data and is not in the
   repository. Still to do for a release: the same on the player's machine.*
   The shaders are game data, so they are translated on the player's machine.
   Needs the translator and DXC built into, or shipped beside, the executable.
3. **Front end first.** *Started. Working: the GPU plugin from daytona_recomp
   (the game runs on it unchanged: vblank, register window, command ring), a
   plume device and a swap chain on the application's window, draws made with
   `DrawVerticesUP` inside the tiling bracket, vertex layouts from the
   declaration the game passed to `CreateVertexDeclaration`, DXT and 8888
   textures (tiled and linear) read through the device's fetch constants,
   blend, depth, viewport, float constants from the device structure, the
   half-pixel offset. Measured on a scripted run: every draw of the boot
   screens is drawn (2 a frame); at the title 2 of 28 a frame, in the menus 11
   to 30 of about 43 to 73, in a race 3 of about 1,975; the rest are outside
   the tiling bracket, or come from vertex and index buffers, and are skipped. The renderer's log lists what it met
   and cannot do yet (each once, "not done yet: ..."): vertex inputs whose
   shader reads them in a component order of its own, texture formats 2 and
   25, primitive type 8, a window that is not the frame's size.* Title screen
   and menus through the native path: 2D draws, DXT and 8888 textures, alpha
   blend, immediate-mode draws. A small shader set and no render-to-texture.
4. **The 3D scene, plain.** Indexed draws from guest vertex and index buffers,
   locked buffers uploaded on unlock, depth, cull, alpha test, one 1280x720
   target with host MSAA in place of the three tiles (the tiling brackets are
   swallowed and `GetDeviceState` answered as the game expects).
5. **Render-to-texture.** Targets as host textures, resolves as copies or
   MSAA resolves, format conversions (16_16, 24_8 depth read as a texture):
   shadows, reflection, bloom, motion blur, colour grading.
6. **Occlusion queries**, answered from host queries or as "visible" first.
7. **Correctness sweep** against the emulated renderer: every stage, every
   car, weather, split screen; the remaining shaders and states as they appear.
8. **Performance and the Steam Deck.** About 2,000 draws a frame needs cheap
   state changes and constant uploads. The emulated renderer's cost on a Deck
   has not been measured yet, so the size of the win is unknown.
9. **Settings that the native path makes possible**: internal resolution,
   ultrawide, frame rate. All after correctness.

## Risks

- **Shader translation correctness.** Before its third fix the translator
  compiled every shader while running 270 vertex shaders' bool-gated blocks
  unconditionally; a compile test does not show that kind of fault. Translated
  output has to be checked on screen against the emulated renderer, shader
  family by family.
- **Bool constants per draw.** The game's shaders are switched by bool
  constants (bones per vertex, rotation, the "uber" shader's options). The
  translated shaders read them from one 32-bit word (vertex bool N = bit N,
  pixel bool N = bit N + 16), which the renderer must fill for every draw from
  `SetVertexShaderConstantB` and its pixel counterpart.
- **Run-time shader building.** If the game's `XMicrocodeBuilder` use depends
  on settings, the set-up translation cache can miss; the renderer then needs
  a translate-on-demand path.
- **State set by inlined code.** Anything written to the device structure
  without a call is invisible to hooks; the shadow has to read it at draw time.
- **Size.** My estimate is 10 to 20 working sessions to a correct race, against
  Daytona's roughly one week of sessions from first picture to defect-free for
  a far simpler frame.

## Open decisions

1. Shaders: translate on the player's machine at set-up, or ship them
   translated in the release.
2. Extract the shared plume core first (Daytona refactor, with its regression
   risk), or build this game's renderer in this repository and extract later.
3. Whether the emulated renderer stays in release builds as a fallback.
