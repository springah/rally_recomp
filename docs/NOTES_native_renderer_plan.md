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
  (seven changes: the vertex point-size export, pixel shader bool constant
  addresses, exec blocks gated by a bool constant, the index bit of an
  instruction's second constant, `setp_inv`, the pixel position divided
  by the internal resolution, and the vertex number with the fetches worked
  out from it).
- The native renderer (`--gpu_plugin=plume`, `src/rl_plume.cpp`) draws the
  boot screens, the title and the menus the same as the emulated renderer, and
  a race with its HUD that is close to the emulated one's, through plume on
  D3D12 from the game's own D3D calls with no emulated GPU running. What is
  still wrong or missing in the race is listed under "Order of work".
- **Frame rate, measured.** The game sets a presentation interval of 1 (60
  frames a second) for the title and menus and of 2 (30) when a race starts,
  and the native path holds both exactly. The emulated renderer manages about
  50 at the title. `RL_PACING_LOG=1` prints the game's own pacing values at
  Swap under either renderer, and the sleeps and timers it asks for.
- **Race speed: the 16 ms timer.** In a race the world is not stepped by the
  frame. A ticker thread (`sub_8279F088`) sets a 16 ms repeating timer with a
  completion routine (`sub_8279EFD8`); each time the routine runs, a worker
  (`sub_826D80C8`) is woken and the world moves on by a fixed 0.016 s.
  On Windows the routine ran about 35 times a second instead of 62.5, so the
  race ran at 0.56 of real time on both renderers. Cause, reproduced outside
  the game: Windows' own repeating timers do not hold a period that is not a
  whole number of its clock interrupts (16 ms: 34 a second; 10 ms: 65), even
  with 1 ms timer resolution in effect. Fix, in the SDK
  (`src/core/threading_win.cpp`): a repeating timer with a routine is a
  one-shot set again at each point of its schedule. With it the routine runs
  62.5 times a second and the race clock advances between 0.95 and 1.00 s
  per real second from run to run. What is left is the game's own rule: its
  tick counter (`sub_82681310`: period 16 ms, the most ticks it lets wait is
  1) keeps one tick and throws the rest away when the worker is late, for
  example while the frame thread holds the lock they share. In a steady
  stretch of a race that is 0 to 3 ticks in 313 (5 seconds); a hitch costs
  more. So a slow frame slows the race a little instead of being caught up,
  as on the console. The fix is commit `a42ceee` on the SDK fork's
  `unified/main` (first made as `56ae554` on branch `fix/win-repeating-timer`);
  the commit this repository pins has it.
  `RL_PACING_LOG=1` prints the timer's rate, the sleeps, the steps and each
  tick counter's ticks made and thrown away.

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
  bytes at the next draw. A register written that way keeps its value until
  the library sends the device's copy of it again: a draw sends the blocks of
  four registers whose bit is set in the 64-bit words at device +0 (vertex)
  and +8 (pixel), top bit first, through `sub_82191700`. The renderer reads
  the two words at each draw and hooks that routine for the other callers.

## The port shares its player features with daytona_recomp

A requirement, not an option: what a player can set or use in Daytona is to be
here too, in the same shape, so that the ports are one family and not two
designs. That is the settings screen (F4 and the pad), internal resolution,
vsync and the frame-rate modes, aspect ratio, the achievements list, the
updater, the set-up window, and the release forms. For the renderer it means:

- the SDK's overlay (ImGui) is drawn by this renderer, as Daytona's draws it,
  so the same settings screen can sit on top;
- the size of the frame the game is drawn at is a setting, not 1280x720 fixed:
  host targets and resolves are sized from the guest's by one scale;
- the same GPU plugin and the same names for settings and ini keys;
- shared code moves to a common place (the planned plume core) rather than
  being copied a second time.

Built so far, each taken from daytona_recomp:

- **The overlay pass** (`rl_plume.cpp`, "the overlay"): the SDK's ImGui
  drawer draws through the renderer onto the window's image after the game's
  picture. The app owns the drawer (`src/main.cpp`), since the GPU plugin
  declines presentation. The settings menu (below) is on it, in the font of the
  menu library (Noto Sans, sized for the window). Overlay textures are never
  uploaded while the pass records (Daytona's rule, from a Steam Deck fault).
- **rally.ini** (`src/rl_settings.cpp`): Daytona's sections and keys for what
  this port has: `[Display]` resolution, fullscreen, monitor, vsync,
  startup_hint; `[Storage]` cache_path, user_data_path, game_path;
  `[Controller]` stick_dead_zone (20 is this game's own, 9 Daytona's), stick_speed;
  `[Diagnostics]` log_level, log_max_files, log_max_file_size_mb, stick_log. Written at
  the first run; the settings menu writes the keys the player changed, each in
  its place, and leaves every other line as it is.
- **vsync** as Daytona has it: no tearing and no wait for the display
  (D3D12 present wait; Vulkan mailbox). It can change while the game runs: a
  flag of each present on D3D12, a new swap chain on Vulkan.
  Off means a present that tears. A Vulkan display without one (gamescope) gets
  the nearest it has: mailbox, which does not wait, else FIFO, which does; the
  log says which, and so does a line "V-Sync now" on the Display page. On without
  mailbox takes one that may tear, and only without that FIFO; the line is there then
  too. On another screen the choice is made again, with V-Sync on or off (Vulkan;
  the window's screen is asked for every two seconds; tried with pretended screens
  only). A
  window that gives no surface (or, on D3D12, no swap chain) is asked again at the
  next picture, and a swap chain that could not be resized is made anew
  (`src/rl_plume_surface.cpp`). Tried only with refusals made on purpose, not with a
  driver that really refused.

**Internal resolution: built** (2026-12-22). `[Graphics]
internal_resolution_scale` in `rally.ini`, Daytona's key: 1 to 6 times the
game's 1280x720, or `window`; a row in the settings menu; it takes effect at the
next frame. How: every picture the game draws into (its render targets, the
pictures it resolves them to, the 8888 views of depth) is made that many times
the game's size each way, and what goes into one (viewports, scissors, clear
rectangles, resolve rectangles) is placed with its coordinates multiplied the
same. Everything else keeps the game's sizes: the shaders' texel sizes and the
half-pixel offset are the game's, and texture coordinates are fractions. The
five pixel shaders that read the pixel position get it divided back (a sixth
change to the translator: `g_PixelScale` in the shared constants), so the
shader file has to be rebuilt. A change of the setting lets every such picture
go between two frames and the next frame makes them again. Checked: title,
menus and a race at 2 and 3 on D3D12 and at 2 on Vulkan, a change from 1 to 3
in the middle of a race, and the row with its save. Edges that are jagged at 1
are clean at 2 and 3, which stands in for the multisampling the renderer does
not do. `window` is the window's own size, as in Daytona (it was the nearest
whole number at first): `WantedFrame` takes the largest picture of the shape
that fits the window once its size has stood still for four frames, a game y
becomes `HostY(y) = y * g_wide_h / 720` rounded like `HostX`, and the last copy
goes into the window one pixel to one. Not judged: the cost on a slower
graphics card, the shadow map and the blur chain being larger too (they are
scaled with everything else), point sprites.

**Aspect ratio, stage one: built** (`src/rl_aspect.cpp`, 2026-12-22).
`[Graphics] aspect_ratio` in `rally.ini`, Daytona's key (`16:9` default, any
`W:H` or number from 4:3 to 32:9, or `auto` for the window's shape), a row on
the F4 screen next to Internal resolution, taken up at the next frame;
`RL_ASPECT` and `RL_TEST_ASPECT` for tests. The 3D scene has the wanted shape
with the game's vertical view (more scenery at the sides, nothing stretched,
culling widened with it); the HUD and the menus are kept at 16:9 by stage two
(below). How, "anamorphic" as the game's own 4:3 mode: the game keeps
drawing 1280x720 and only its camera gets the wanted aspect, through a hook on
its one perspective builder (`sub_825BF6D8`; its four callers are the main
camera, init, a culling frustum of the main camera and a visibility test, none
a shadow or reflection camera) and the one other reader of the aspect float
(`sub_82758B28`, a view-space quad); the table the float comes from is in
read-only memory and cannot be written. The renderer makes every picture
`g_wide_w / 1280` times the game's width (`HostX`, one rounding rule for
picture sizes, rectangles, viewports and resolve boxes) and `g_scale` times
its height, and the present shows it at the exact shape. At 16:9 every number
is what it was. Known and left: the pixel-position shaders get one scale for
both axes (wrong across when not 16:9; not seen on screen), and the blur and
glow are stretched sideways with the picture. Checked: 16:9 unchanged against
the build before, 21:9, 32:9 and 4:3 standing and driving, title and menus,
Vulkan, internal resolution 2, changes of shape and scale mid-race.

**Aspect ratio, stage two: built** (`src/rl_plume.cpp`, `Hud2DKindOf` and the
comment above it, 2026-12-22). At any shape but 16:9 the game's 2D sits in the
centre 16:9 block of the picture (at 4:3, the block is as wide as the picture
and centred down it), and what covers the whole screen still covers the whole
picture. The game's 2D is all DrawVerticesUP with one vertex shader
(4a2932a7...) whose positions are already the screen's -1..1, into a 1280-wide
target (the picture, or a 1280x720 layer laid on later with 96e85b58...). The
rule works vertex by vertex, because one draw can hold a full-screen strip and
a small panel together: a corner ON a side edge stays, every other corner
(past the edge too) is squeezed towards the centre; a layer piece laid on with
96e85b gets its texture coordinates moved alike. The rev counter's ring is the
one HUD piece drawn otherwise (an indexed quad with the post chain's shader
219c5549..., from a small vertex buffer of its own): that draw gets a squeezed
viewport instead. So fades, solid backdrops, the loading pictures, the
leaderboard rows and the TIME OVER banner's strip fill the wider picture
(stretched), and the HUD, text, logos, boxes and tables keep their shape. The
menus' backdrop, preview card and card stack, the AT/MT cards and the course
arrows are 3D. `RL_ASPECT_HUD=0` turns stage two off. Fixed 2026-12-27
(`src/rl_aspect.cpp`, what is said there about `sub_82758B28` and `sub_8277EC58`):
the title's SEGA RALLY logo is 3D too, a quad as wide as the aspect says, and was
stretched with it; it has its own shape now. And at a picture narrower than 16:9
the menus' camera keeps the game's width of view, so that cards and logo shrink
with the 2D and no longer run into the text above them; a race keeps its height
of view. Known: a piece that slides in from past the edge shows in the side
strips before it reaches the 16:9 block.

**The race HUD at the edges: built** (`src/rl_hud.cpp`, 2026-12-22). `[Graphics]
hud_position` = `centre` (default) or `edges`, Daytona's key. The game makes each
element of its HUD in a function of its own (called from `sub_82697160`), and
every quad of its 2D goes through `sub_820F8720`: while one of the functions of
the side elements runs, a quad that lies wholly in the left or right third of the
screen is marked by moving it 16 screens out, and `Squeeze2DVertices` takes the
mark off and moves the piece to that edge. So the rule goes by what an element
is, not by where a draw happens to be: driver names and menus are never moved.
The HUD of races of two or more players is made by other functions and stays in
the middle.

**The settings menu** (`src/rl_menu*.cpp`, 2026-12-23): the `ports_menu` library
Daytona uses, with this game's settings, pages and words; it took the place of
the SDK's dialog, which only the emulated renderer still shows
(`src/rl_settings_rows.cpp`). The renderer has four things for it: a hook outside
the overlay's pass, where a texture may be made (`SetOverlayPrepare`), a way for
the window's thread to change the overlay between two pictures without waiting
(`TryBetweenDraws`), the window's size in pixels (`WindowPixels`), and V-Sync on
the running game. The game is not paused; `FilterPad` (`src/rl_pause.cpp`) hands
it a pad at rest while the menu has the input. The window's size changes at
once; the SDK's `window_width` and `window_height` are left as they were, since
the console's video mode is worked out from them. The steering wheel's pages are
the library's, with this game's words (`src/rl_menu_wheel.cpp`); no real wheel has
met them yet. Of Daytona's stick rows two are here (2026-12-24, `src/rl_stick.cpp`):
"Stick response" is not, this game's curve is a straight line.

**Frame rate: built** (`src/rl_frame_rate.cpp`, 2026-12-22). `[Display]
refresh_rate` in `rally.ini`, Daytona's key: `game` (the default: 60 in the
menus, 30 in a race), `60`, `display` or a number up to 480. It is also a row
on the F4 screen and takes effect at the next picture. How it works: the
library's Swap lets one picture through every `interval` vblanks, and the game
asks for 1 in the menus and 2 in a race; the setting writes 1 where the game
asked for 2 and, above 60, raises the plugin's vblank tick (`plume_vblank_hz`).
Nothing is blended as in Daytona: the race world is stepped by its own 16 ms
timer and the frame routine already draws each picture part of the way between
two steps. Measured with the tick at 120 and at 100: the boot screens, the
menus and the race clock keep the times they have at 60.

Two things had to be put right for it:

- *The race clock.* The step counter (`sub_82681310`) lets one step wait and
  throws the rest away. The timer wakes a fraction of a millisecond early or
  late and the counter works in whole milliseconds, so a wake that is a hair
  early makes no step and the next owes two, one of which was lost: 3 steps in
  a hundred at 60 pictures a second, 6 at 100, and the race clock ran that
  much slow (0 to 1 in a hundred at 30). The hook now lets three wait for the
  race worker's call (`src/rl_timing_probe.cpp`; `RL_TICK_CAP=1` is the game's
  own). Measured after: 0 thrown away, 28 race seconds in 28 real ones.
- *A sprite list that moves per call.* `sub_826C39A0` (a list of sprites of
  player 0 whose size follows the car's speed; it only fills a vertex buffer)
  moves its items by a fixed amount each time it is called. It is called at the
  game's own rate now however many pictures are drawn
  (`RL_SPRITES_EVERY_PICTURE=1` is the old way). Found by reading; which effect
  it is on screen has not been identified.

Not judged, and they need eyes: whether anything else moves by a fixed amount a
picture (the object callbacks behind `sub_826BD9E8` could not be read), and the
feel. `refresh_rate = display` on a display under 60 Hz gives 60.

**Where the frame thread's time goes.** `RL_PROFILE=<start>,<length>` samples
the frame thread a thousand times a second and `scripts/profile_report.py`
turns the samples into names with `rally.map` (BUILDING.md). The first profile
of a race (Tropical, the jungle, 2026-12-22) and what it led to:

| What | Share of the thread | Done |
|---|---|---|
| The trace census (`rl_d3d9_trace::Record`: a lock, two look-ups and three set inserts at every draw) | 6.5% | only when `RL_TRACE_D3D9` asks |
| Reading the clock for the "ms a frame" report, eight parts a draw | about 5% | one frame in eight is timed |
| Constants: comparing and copying two 4 KB blocks a draw | 9% | each shader gets only the registers it reads (the shader file says how many: 28 of 256 on average; all 256 for the 57 shaders that pick a register by a computed index) |
| Setting the pipeline, layout, four descriptor sets, viewport and scissor at every draw | about 3% | a draw sets only what differs |

A race frame in the jungle went from 15 to 20 ms to 12 to 14 ms (70 to 80
pictures a second with `refresh_rate = display` on a 100 Hz display); the open
stretches are faster. After that the thread is 42% in the game's own code, 34%
in the renderer, 6% in the graphics driver and 5% in locks and the allocator.
The renderer's largest parts now: converting the grass (6.6%, about 210,000
vertices a frame that the game rewrites), finding kept buffers (about 7%),
texture look-ups and the change probe (about 6%), the renderer's lock taken at
every call (about 3%). The larger step is still to record on the game's thread
and draw on another.

A second pass with the profiler the same day took the renderer's part of a
race frame on the game's thread from 8.1 ms to 5.0 ms (the picture is the same
to the pixel in a still scene):

| What | Was | Done |
|---|---|---|
| Converting the vertices the game writes every frame (the grass) | 6.5% | on up to three helper threads while the frame goes on; the frame waits for them before it is submitted. Only for vertices in a buffer the game is not locking and does not pass with the draw. `RL_PLUME_CHECK_ASYNC=1` converts both ways and compares: 0 of 240,000 batches differ in Tropical and Canyon. On the game's thread: 1.0 ms to 0.13 ms |
| Finding a draw's kept vertex buffers | about 7% | the answer for a stream is remembered for the frame |
| Texture look-ups and decoding the fetch constants | about 6% | a sampler whose fetch constant is the same as at its last draw keeps its texture and sampler (not for pictures the game resolves into, and not across a resolve) |
| The change probe hashing a byte at a time | 3% | two words at a time |
| `rl_guest_mem::Readable` taking the SDK's lock at every call | 3% | a range found readable counts as readable for the rest of the frame |
| The renderer's `std::mutex` | 3% | the system's slim lock |
| Reading the clock for the report, and a lock for each draw's shader hashes | about 2% | one frame in 32 is timed; the hashes are asked for once a frame |

After it the frame thread is 52% in the game's own code, 24% in the renderer,
7% in the graphics driver. A race frame in Tropical's jungle averages about
12.7 ms on this PC (it was 15 to 17 before this pass). What a second thread for
the drawing could still take off is the driver's and the recording's share,
about 3 ms; whether that is worth its size is better judged on the Steam Deck.

**A long run.** Seven minutes of one race to "time over" and the result
screen with its replay: process memory flat at 1.25 GB, kept buffers 18 to
33 MB, guest textures about 92 MB, 580 to 615 heap slots in use (textures
are let go and slots handed out again as the game moves on), no errors.

**A check for flicker** (2026-12-22). Method: a burst of 40 to 60 captures of
the window, a few milliseconds apart, compared pixel by pixel. A moving scene
tells nothing that way (stones, grass and scenery all change), so the car is
left standing on the start line, where the camera is still and the world is
live; a paused race and the title change by no pixel at all. Two faults turned
up, both older than the frame rate work and both there at 30 pictures a second:

- *The rev counter's ring broke into small rectangles that moved every
  picture.* Its pixel shader (`8c14a78fe15972ac`) chooses between "lit", "red"
  and "nothing" with the predicate instructions, and XenosRecomp translated
  `setp_inv` without its "0 when the source is 1" case, so the "nothing" branch
  never ran and the shader left its colour unwritten there: whatever the GPU
  had. Fixed in the translator (`tools/xenosrecomp-rally.patch`, the fifth
  fix; it is the only one of the 1,056 shaders that uses the instruction).
  `rally_shaders.bin` must be rebuilt.
- *Fine dark streaks on the car's paint that changed from picture to picture.*
  The shadow map is drawn into a 16_16 target (depth and depth squared, blurred
  twice). That format holds -32 to 32 in steps of a 1,024th; the host target was
  half floats, which are far coarser over most of that range, and the shadow
  test's noise showed as streaks on every lit surface the car's shadow map
  covers. The target is two 32-bit floats now (`RL_PLUME_HALF_SHADOW=1` is the
  old one). The car matches the emulated renderer after it.

What still changes in a still scene after the two fixes: the timer's digits, the
waving grass and the idling car's edges, the same as under the emulated
renderer (43 against 45 pixels a picture on the car). Checked on D3D12 and
Vulkan. Not covered by this method: anything that only flickers while moving.

Seen on the way: with the car standing the kept buffers hold about 260 MB (the
grass buffer is not rewritten then and is kept, in several pieces); it goes back
to about 11 MB when the car drives off.

**Native against emulated, pixel by pixel** (2026-12-22). With the car left
standing on the start line both renderers show the same scene, so one capture
of each can be subtracted. Done for Tropical, Canyon and Alpine. What it found:

- *The native picture was darker in the middle tones* (128 showed where the
  emulated picture had 140; black and white agreed). The game sets a display
  gamma ramp (`D3DDevice_SetGammaRamp`; the library keeps it in the device
  structure at +15280: red, green and blue, 256 entries of 16 bits), which the
  console applies as the picture leaves for the screen. It is in no picture
  the game draws, so the native renderer had never applied it. It is in the
  last copy into the window now (`main_ps_ramp` in `shaders/blit.hlsl`, a
  256-entry texture; `RL_PLUME_NO_GAMMA=1` leaves it out). After it the mean
  colour of the two pictures agrees to one level in all three stages.
- *Distant textures were sharper in the emulated picture* (a rock face in
  Alpine). Not a fault here: the SDK's emulated renderer forces 4:1
  anisotropic filtering on every texture with mip levels by default
  (`anisotropic_override` = 3), and the native renderer does what the game
  asks. The same is offered as a setting: `[Graphics] anisotropic_filtering`
  = `app` (the default), `off`, or 2 to 16 (read at start). With 4 the rock
  agrees.

- *Bright courses were too bright, in both pictures alike* (the sand of Tropical
  was white). The game measures how bright its picture is with occlusion queries
  and picks one of the course's two sets of numbers for the last colour pass.
  The GPU plugin answers every query with 1000 pixels, and so does the emulated
  renderer, so the dark set always stayed. The native renderer counts the
  pixels itself now, from a small copy of the measured picture
  (`src/rl_brightness.cpp`, `RecordBrightness` in `src/rl_plume.cpp`). The
  emulated picture is still too bright there. The other queries, the sun's
  among them, still get 1000.

What still differs after that: edges (the emulated picture is multisampled),
the timer's digits, and what moves (grass, bushes, the crowd). Mean difference
7 to 15 of 765 a pixel, nearly all of it at edges.

**The dust and the motion blur** (2026-12-23). Two faults that comparing still
scenes could not show, because both need a moving car:

- *Dust and spray were thin slivers that jumped about, with no cloud.* On the
  console a vertex shader starts with the vertex's number in r0.x and fetches the
  record it likes. Two of the 390 (`d84b3cde54bf5c14`, into the scene, and
  `722f60221ea42ea9`, into a 640x360 layer laid over it) use that: one 24-byte
  record a puff, four vertices, record = number / 4, corner = the rest. The
  translator started r0 at 0 and the renderer gave vertex n record n, so one
  shape was made of four puffs. Now the translator follows the number through a
  shader (`analyseVertexNumber`): the shaders that compute with it get it as an
  input (`VERTEXNUMBER`), and each fetch's divisor goes into the shader file
  (version 2; an older file is built again once). The renderer lays the vertices
  out to match (`GatherVertices`) with the game's number, not the host's, which
  differs once a quad has become six vertices. The HLSL of the other 1,054
  shaders is the same to the byte.

  The input's place in Vulkan is the lowest location the shader's own inputs
  leave free: Vulkan promises 16, so no device needs asking. What the rule does
  not cover is refused, not guessed: a shader with no location free, a fetch by
  any index but the number divided by a power of two, and a rectangle list drawn
  from the number (its fourth corner has none). Such draws are left out and the
  log says so once; the rest of the picture is drawn. No shader of this game is
  refused. Subroutine calls in a shader are not followed.
- *No motion blur on D3D12.* plume's D3D12 pipeline never took the stencil
  reference from its description, so every stencil test there compared with 0:
  the mask that says "blur the world, not the car" (`BuildDepthView`) stayed
  empty. Vulkan had the blur all along. Fixed in plume
  (`D3D12GraphicsPipeline`). So the smear that the stencil work cured had been
  cured on D3D12 by having no blur at all.

plume's D3D12 path was read beside its Vulkan path for more of the same. Three
more things of the pipeline description do not arrive, and are left: the shader
switches (`specConstants`; this port compiles them into its DXIL), blending set
for each colour target (`IndependentBlendEnable`; every pipeline here has one
target), and the strip restart value, always 0xFFFF. A strip with 32-bit indices
would need 0xFFFFFFFF; none was in the one race frame looked at, which is not
proof that the game has none.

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
   *Done on Windows (2026-12-22): the translator is built in and the compiler
   is loaded from beside the executable; a shader the file lacks is built on
   worker threads the first time the game creates it, a draw that needs one
   waits for it, and the file is written when they are done (BUILDING.md).
   A first run with no file: 1,056 shaders in 5.4 s for D3D12, 3.8 s for
   Vulkan, on ten threads. Still to do: the same on Linux (the compiler is a
   shared object there), and shipping the two compiler libraries with a
   release and their licence texts. Since done (2026-12-22): the file lives in
   the cache folder (`[Storage] cache_path`; one beside the executable is still
   read), a failed write is said once in the log, "Preparing shaders: n of m"
   shows while builders are busy, and a message box says that the shader
   compiler (`dxcompiler.dll`) is missing or does not work when the file has nothing
   usable. The native renderer
   is now the default; `--gpu_plugin=xenos` gives the emulated one.*
3. **Front end first.** *Done: boot screens, title and menus match the
   emulated renderer's pictures (compared at the same moments; the menu movies
   dissolve between clips, so compare more than one frame).* What it took, all
   measured on this game:
   - Every surface the game draws to names the same place in the console's
     video memory, and the game relies on that: it draws through one surface
     object and carries on through another. A host target stands for a place, a
     size, a format and a multisampling, not for a surface object.
   - A resolve is a copy into a host image kept by the destination texture's
     physical address; a sampler that later names that address gets the image.
     The picture shown at Swap is the image of the texture passed to Swap.
   - The 16_16 targets are resolved with an exponent bias of -5 (a texel reads
     as a 32nd of what was drawn); that resolve is drawn with the renderer's
     own copy shader (`shaders/blit.hlsl`), which also scales the picture into
     the window.
   - The game reads resolved depth through a second texture on the same memory
     declared 8888 and puts its stencil byte into the picture's alpha; the
     renderer builds that view (`DepthBytesView`).
   - The colour-grading table is a 16x16x16 volume texture the game rewrites;
     its slices are 32 rows apart in memory although it is not tiled.
   - Rectangle lists, fans and quad lists are rebuilt as triangle lists.
4. **The 3D scene, plain.** *Started: a race is drawn (about 1,980 draws a
   frame, HUD included). Draws from the game's vertex and index buffers read
   the streams through the device's vertex fetch constants and the index
   buffer through its object; each draw converts the vertices it names (no
   cache yet). The constants the game writes straight into the command stream
   are read at the next draw and laid over the device's. Still wrong or
   missing: the final composite is over-bright (the main scene pass itself is
   right), one shader pair fails to build, texture format 54, render target
   format 2, the stencil test, culling, multisampling, scissor. Time on the
   game's thread in a race frame: about 16 ms, 10 of it converting vertices,
   plus 10 ms waiting for the GPU. Since then:
   - **Stencil.** The race's final composite (`ps 6f16966356aff737`) blurs for
     camera motion only where a stencil mark is set: about 100 draws a frame
     write stencil 0 or 0xFE, and the byte rides into the picture's alpha
     through the 8888 view of resolved depth. Depth targets now have a stencil
     plane, draws apply the game's stencil state, and the view is filled by
     stencil value at the depth resolve. That removed the smear over the whole
     picture. (plume cannot read a stencil plane as a texture, and its
     read-only depth view leaves stencil writable; both are worked around in
     `BuildDepthView`. A depth and stencil texture needs an explicit view to
     be sampled, or D3D12 drops the device.)
   - **Frame time.** The GPU runs a frame while the game makes the next one
     (two sets of command list, fence and upload memory), and vertex and index
     buffers the game is not locking are converted once, whole, and kept
     (checked once a frame by a sample of their bytes). A race frame's time in
     the renderer went from about 26 ms to about 9 to 13, of which vertices
     about 5 (the buffers the game rewrites every frame).
   - With the indexed draws skipped the race still holds exactly 30: the frame
     rate there is the game's own choice, not a limit of the renderer.
   - **Culling** from the game's state (PA_SU_SC_MODE_CNTL), except on the
     primitives rebuilt as triangles here. Nothing went missing at the title,
     in the menus or in a race.
   - **Grass.** Blades of the instanced grass were stretched across the
     screen. The cause was in the shader translator: an instruction can name
     two constants, each with its own "indexed by the address register" bit,
     and the translator used the first constant's bit for both. Eight grass
     shaders read one instance's data for every instance. Fixed in
     `tools/xenosrecomp-rally.patch` (the fourth fix); the shader file has to
     be rebuilt.
   - **Also in:** the scissor rectangle, 10-bit render targets, cube
     textures, the alpha blend factors of a separate alpha blend, linear
     textures with rows padded to 32 texels.
   - **Housekeeping after a review of the renderer.** Texture uploads are
     recorded with the frame and no longer wait for the GPU one by one; kept
     vertex and index buffers and textures that nothing has used for a while
     are let go, and heap slots are handed out again; a resolve whose picture
     changes size takes a new slot; only the samplers a shader reads are
     looked at (the shader file records them); a frame is still finished when
     the window is minimised; a window resize waits for the frames in flight.
   - **Vulkan** (`RL_PLUME_BACKEND=vulkan`, on Windows) draws the same
     kind of picture (compared by eye; of a moving car only since 2026-12-23,
     because D3D12 had no motion blur before that). The game's shaders are compiled for it with Y turned over, so
     only the renderer's own copy shader needs a viewport of negative height.
     Each frame set has its own pair of semaphores, so frames overlap there
     too. Converting vertices costs more than twice as much there (about 14
     ms a race frame against 6): not looked into.
   - **Mip levels** of 2D and cube textures, laid out by the console's rules
     (the SDK's texture code is the reference): level 0 at the base address,
     the rest at the mip address at power-of-two sizes, the smallest sharing
     one image at fixed places. Samplers carry the game's mip filter, lowest
     level, bias, anisotropy and border colour. A level of a block format
     that is not whole blocks across is left out. `RL_PLUME_NO_MIPS=1` reads
     level 0 only.
   - **Border colour.** The ground outside the car's shadow map was dark: the
     game samples the shadow map with a white border and got black.
   - **Alpha to mask.** Chain-link fences and nets set alpha to mask and no
     alpha test: on the console alpha picks how many samples of a pixel are
     written. With one sample a pixel that is a cut at one half; without it
     the gaps were as solid as the wires (a black wall in Canyon and Alpine).
   - **Stages.** Tropical, Canyon and Alpine (Quick Race; Lakeside is locked)
     each compared with the emulated renderer over three points of a lap.
   Not done: multisampling. Host multisampled targets are the right way (a
   supersampled frame would double the pixel positions the game's shaders
   read), but the depth and stencil target is read back through an 8888 view
   drawn with a stencil test, which needs a plan for a multisampled depth
   target first. The internal resolution setting (built since, see the
   features section) covers most of it.*
   Indexed
   draws from guest vertex and index buffers,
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
  unconditionally, and before its fourth it indexed the wrong constant in
  eight grass shaders; a compile test does not show that kind of fault. Translated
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
   *Decided 2026-12-31: no; it is a developer's build option (`RALLY_EMULATED_GPU`, BUILDING.md).*
