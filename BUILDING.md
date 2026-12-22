# Building SEGA Rally Online Arcade from source

The layout and the steps are daytona_recomp's; that repository's BUILDING.md
explains each of them at more length.

## Prerequisites

| Tool | Version | Notes |
|------|---------|-------|
| CMake | 3.25+ | |
| Ninja | any | `winget install Ninja-build.Ninja` |
| LLVM / clang | 20+ (validated on 22) | The build uses the **clang++** (GNU) driver targeting the MSVC ABI |
| Git + Bash | any | `scripts/regen.sh` is a bash script |
| Python 3 | any | `scripts/extract_game.py` |

**Windows:** the clang++ build targets `x86_64-pc-windows-msvc`, so it needs the
MSVC headers and libraries and the Windows SDK (a "x64 Native Tools" prompt sets
them; `build.ps1` enters that environment by itself).

## Game files

Provide your own SEGA Rally Online Arcade XBLA package (a LIVE/STFS file with no
extension, under `Content\0000000000000000\58410AC2\000D0000\` on the console's
storage) and extract it from the repository root:

```sh
python3 scripts/extract_game.py <package>
```

This unpacks the package into `extracted/` (the game data root for a
build-folder run, passed as `--game_data_root=extracted`) and copies the
executable to `assets/default.xex` (the codegen input). `game/`, `extracted/`
and `assets/` are gitignored.

The package this tree was prepared against: title `58410AC2`, media ID
`210F5728`, version 0.0.0.2, 1,314,652,160 bytes, sha256
`a88feb99d93d605712a8df2fb055ff486c229bc2e06903bcee82b65bef428a19`;
`default.xex` sha1 `548128725a5f1e89c32565a1a95ce81bd1b0bce4`.

## Build

### The short road (Windows): `build.ps1`

```powershell
git clone -c core.symlinks=true --recurse-submodules <repo-url> rally_recomp
cd rally_recomp
.\build.ps1 -GameSource "D:\path\to\your\content\package" -Run
```

`build.ps1` fetches missing submodules and repairs libmspack's symlinks,
installs any missing tool through winget, enters the x64 developer environment,
builds the ReXGlue CLI, extracts your package (skipped when `extracted/` and
`assets/default.xex` already exist, so a bare `.\build.ps1` is a rebuild), runs
`scripts/regen.sh`, and builds the `win-amd64-release` preset. The compiler
output goes to `out/build/*.log`.

### By hand

```sh
# 1. the ReXGlue CLI
cmake --preset win-amd64 -S thirdparty/rexglue-sdk -B thirdparty/rexglue-sdk/out/build/win-amd64
cmake --build thirdparty/rexglue-sdk/out/build/win-amd64 --config Release --target rexglue

# 2. the recompiled code (generated/, gitignored)
scripts/regen.sh

# 3. the game
cmake --preset win-amd64-release
cmake --build out/build/win-amd64-release --target rally
```

The [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) is a submodule at
`thirdparty/rexglue-sdk`, pinned at a recorded commit of the
[springah/rexglue-sdk](https://github.com/springah/rexglue-sdk) fork
(branch `fix/win-repeating-timer` at `56ae554`: daytona_recomp v1.2.16's
pin plus two changes this game needs, the `physical_alloc_slack` setting and
repeating timers that hold their period on Windows, without which a race
runs at about half speed). Set `REXSDK_DIR` at
configure time to build against another checkout.

Function-entry seeds the analyzer cannot find on its own live in
`rally_functions.toml`.

After a change to the hand-written sources, `scripts\incbuild.ps1` rebuilds only
what changed (no code generation; `build.ps1` regenerates everything and the
whole game compiles again).

To make a zip for players from the release build, see
[RELEASING.md](RELEASING.md): `scripts\stage_release.ps1 <version> -DxcDir
<DirectXShaderCompiler release folder>`, with the hand checks before
publishing. The version is `project(rally VERSION ...)` in `CMakeLists.txt`.

## Tools for looking into a run

- `rally.map` is written beside `rally.exe`. `python scripts/resolve_map.py
  <rally.map> <offset>` turns a crash's fault offset into a function name
  (`sub_XXXXXXXX` is the guest function at that address).
- `REX_HARVEST_INVALID=1` in the environment makes the SDK log calls to guest
  addresses that are not registered functions and carry on, instead of stopping
  at the first. Each one logged needs a seed in `rally_functions.toml`.
- `RL_TRACE_D3D9=1` logs, every 600 frames, how often each of the game's D3D9
  entry points was called and how many shaders were created and drawn with
  (`src/rl_d3d9_trace.cpp`), with a census of primitive types, texture formats,
  render targets and resolves. `RL_DUMP_SHADERS=1` also writes the shader
  containers the game creates to `rl_shaders/` in the working directory.
- `RL_DUMP_FRAME=3000` (or `400,3000`, or `1200:600:4` for start:step:count)
  writes `rl_frames/frame_<n>.txt` for those frames: every draw with the state
  it ran under, the clears, resolves and target changes in between, and a table
  of the frame's passes (`src/rl_shadow.cpp`).
- `RL_PROFILE=95,20` samples the frame thread for 20 seconds, starting 95
  seconds after the first picture, and writes `logs/profile_<pid>.txt`
  (`src/rl_profile.cpp`, Windows). `python scripts/profile_report.py
  <profile> <rally.map> [rows] [part of a name]` prints where the thread was by
  function, by source file or DLL and by caller; with the last argument, who
  calls the functions with that in their name. The map file must be the one
  written with the exe that made the profile.
- `RL_AUTOPILOT_SCRIPT="26:Start 34:A 42:A 50:A 58:A 72:Drive"` presses pad
  buttons at the given seconds where the game reads its controller, so a test
  run needs no input to the window (`src/rl_autopilot.cpp`). That script goes
  from the title screen into a Championship race and holds the throttle.
- `scripts/capture_window.ps1 -ProcessId <pid> -OutFile <png>` saves a picture
  of the game's window, also when it is behind other windows.

## The native renderer (being built)

The game is drawn by the native renderer, `src/rl_plume.cpp`, by default: the
boot screens, the title, the menus and a race. `--gpu_plugin=xenos` on the
command line draws through the SDK's emulated GPU instead, the reference the
native renderer is checked against. See `docs/NOTES_native_renderer_plan.md`.

It needs the game's shaders translated, on the machine that has the game. The
game does that itself: XenosRecomp's translator is built in
(`thirdparty/xenosrecomp`, `src/rl_shader_build.cpp`), and with the DirectX
shader compiler's two libraries beside the executable (`dxcompiler.dll` and
`dxil.dll`, from a DirectXShaderCompiler release or from
`thirdparty/dxc-bin/bin/x64` of a XenosRecomp checkout) a shader that
`rally_shaders.bin` does not have is translated and compiled the first time the
game creates it, on threads of its own, and the file is written to the cache
folder (`[Storage] cache_path` in `rally.ini`, `cache` beside the executable by
default) when they are done. A file beside the executable, where earlier builds
kept it, is still read when the cache folder has none; what is built after that
goes to the cache folder. If the file cannot be written, the log says so once
and the game goes on with the shaders in memory. The game creates all 1,056 of
its shaders as it starts: a first run builds them in about five seconds on a
twelve-thread processor, while the boot screens show with "Preparing shaders:
n of m" at the bottom left. Only the form the renderer in use needs is built
(DXIL for D3D12, SPIR-V for Vulkan); the other is added by the first run that
needs it. Without the two libraries the game draws only what the file already
has, and when the file has nothing usable either, a message box names the two
files and the game ends. Windows only so far.

The same file can be made ahead of time, which is how the translator is
worked on:

1. Build XenosRecomp (https://github.com/hedge-dev/XenosRecomp, commit
   `990d03b`) with `tools/xenosrecomp-rally.patch` applied (`git apply`).
   `thirdparty/xenosrecomp` is the same translator: keep the two the same.
2. Run the game once with `RL_DUMP_SHADERS=1` set, up to the title screen. It
   writes `rl_shaders/` beside the executable.
3. Make the shader file beside the executable:

```sh
python scripts/build_shader_cache.py out/build/win-amd64-release/rl_shaders <XenosRecomp folder> \
    out/build/win-amd64-release/rally_shaders.bin <a scratch folder>
```

A file built by the game and one built by the script hold the same entries
(checked: flags, switches, vertex inputs and DXIL sizes of all 1,056).

`rally_shaders.bin` is made from the game's data: do not commit or share it.

`RL_PLUME_BACKEND=vulkan` runs the native renderer on Vulkan instead of D3D12
on Windows (a test switch; it draws the same pictures). When D3D12 offers no
device the renderer tries Vulkan by itself; when neither works a message box
says so and the game ends.

Under the native renderer F4 opens the settings screen, and `rally.ini` beside
the executable (written at the first run) holds the settings, with the same
sections and keys as daytona_recomp's `daytona.ini`.

Switches for looking into the native renderer (environment variables):

- `RL_PLUME_DUMP_PASSES=<frame>` writes what every resolve of that frame left
  in its destination to `rl_frames/pass_*.ppm`: where in a frame a picture
  goes wrong.
- `RL_PLUME_DUMP_TEXTURE=<width>x<height>` writes the first few textures of
  that size as the renderer reads them.
- `RL_PLUME_TRACE_PS=<pixel shader hash>` logs what the first draws with that
  shader sample and their first constants. `RL_PLUME_TRACE_VS=<vertex shader
  hash>` logs, once every 300 frames, some of the vertex constants of each
  draw with that shader and how many were written directly.
  `RL_PLUME_LOG_LAYOUTS=1` logs each vertex layout the renderer builds.
- `RL_PACING_LOG=1` logs the game's own frame pacing values at Swap and the
  sleeps and timers it asks for (works with the emulated renderer too).
- `RL_PLUME_SYNC=1` waits for the GPU at every frame, `RL_PLUME_NO_KEPT_BUFFERS=1`
  converts vertices at every draw, `RL_PLUME_SKIP_INDEXED=1` skips the indexed
  draws: for comparing frame times. `RL_PLUME_NO_CULL=1` draws both faces of
  everything.
- `RL_PLUME_LOG_CONVERTED=1` lists, in each report, the buffers whose vertices
  were converted at the draw instead of kept, and why.
- `RL_PLUME_SCALE=2` draws at that internal resolution whatever `[Graphics]
  internal_resolution_scale` says (0 = the window's), and
  `RL_TEST_SCALE=<swap>:<scale>` picks that scale at that swap, as the settings
  row would.
- `RL_ASPECT=21:9` draws the picture at that shape whatever `[Graphics]
  aspect_ratio` says (`W:H`, a number, or `auto` for the window's shape; 4:3 to
  32:9), and `RL_TEST_ASPECT=<swap>:<shape>[,<swap>:<shape>...]` picks those
  shapes at those swaps, as the settings row would (for a change mid-run).
  At any shape but 16:9 the game's 2D (HUD, menus, text, loading box, result
  tables) is drawn in the centre 16:9 block and what covers the whole screen
  still does (`Hud2DKindOf` in `src/rl_plume.cpp`); `RL_ASPECT_HUD=0` turns
  that off (the 2D stretched with the picture, as before it).
  `[Display] resolution` in `rally.ini` sets the window's size, also over
  `--window_width` / `--window_height` on the command line.
- `RL_PLUME_NO_GAMMA=1` leaves the game's display gamma ramp out of the last
  copy into the window, and `RL_GAMMA_LOG=1` prints some of the ramp's entries.
  `RL_PLUME_ANISO=<n>` overrides `[Graphics] anisotropic_filtering` (-1 the
  game's, 0 none, 2 to 16), `RL_PLUME_LOG_SAMPLERS=1` lists each sampler's
  settings as it is first made, and `RL_PLUME_TEST_BIAS=<levels>` adds to every
  sampler's level-of-detail bias.
- `RL_PLUME_ASYNC_CONVERT=0` converts every draw's vertices at the draw instead
  of on helper threads, and `RL_PLUME_CHECK_ASYNC=1` converts both ways and
  logs how many batches differ (slow: it reads the converted vertices back).
- `RL_PLUME_REREAD=256x256` reads textures of that size from guest memory again
  every frame, whatever the change probe says, and `RL_PLUME_HALF_SHADOW=1`
  gives the 16_16 shadow target its old half-float form: for comparing.
- `RL_PLUME_NO_MIPS=1` reads only the first level of every texture.
  `RL_PLUME_VSYNC=0` or `1` overrides `[Display] vsync`.
- `RL_FORCE_INTERVAL=<n>` puts that presentation interval in force whatever
  `[Display] refresh_rate` says (1 = every vblank, 2 = every second one).
  `RL_TICK_CAP=1` gives the race's step counter the game's own limit back, and
  `RL_SPRITES_EVERY_PICTURE=1` steps the per-call sprite list at every picture
  (see the notes on the frame rate).
- `RL_PLUME_WHOLE_CONSTANTS=1` sends every draw all 256 constant registers of
  each stage instead of the ones its shaders read, `RL_PLUME_SET_ALL=1` makes
  every draw set all of its state again, and `RL_PLUME_TIME_ALL=1` times every
  frame for the "ms a frame" report instead of one in eight: for comparing.
- `RL_SETTINGS_TEXT_SIZE=large` (or `larger`) sets the settings screen's text
  size for one run.
- `RL_TEST_OPEN_SETTINGS=<swap>` opens the settings screen at that swap, and
  `RL_TEST_SAVE_SETTINGS=<name>=<value>` then sets that setting and saves: for
  checks that need no key press.
- `RL_TEST_PAUSE=<start>,<length>[;<start>,<length>...]` pauses the game for
  that many seconds from that many seconds after the process started: a trial
  of the pause the shared options menu will ask for (`src/rl_pause.h`). Paused,
  no task of the game runs, the last picture is presented again at the game's
  rate (the F4 overlay still opens and draws over it), the race makes no step
  and the game's sound is held. `RL_TEST_PAUSE_CLOCK=1` also holds the game's
  own clock, so menu timers (the title's wait before the attract demo) do not
  count the pause; `RL_TEST_PAUSE_SOUND=keep` leaves the sound running.
  Paused, the game reads no key, button or keystroke; after the pause, a key or
  button held then that the game did not see held before the pause reaches it
  only once it has been let go (`RL_TEST_PAUSE_RELEASE=off` turns that off, as
  a control). The SDK's `MNK_KEY_SCRIPT="38:Return 46:Space:3000"` holds
  keyboard keys through the key binds without touching the desktop, for these
  checks.
- `RL_TEST_NO_DEVICE=1` acts as if neither D3D12 nor Vulkan were there, and
  `RL_TEST_NO_COMPILER=1` as if the two compiler libraries were missing: for
  seeing the start-up messages on a PC that has everything.
- `RL_NOAUDIO=1` never opens a sound device (silent, for unattended runs), and
  with it `RL_AUDIO_DUMP=<file>` writes the game's front left and right sound
  to that file as raw 32-bit float stereo at 48 kHz. Without a sound device the
  game goes on in silence and the log says so (`src/rl_null_audio.cpp`).
- `RL_DUMP_FRAME` (above) works with either renderer.

`shaders/blit.hlsl` is the renderer's one shader of its own (the copy, the copy
through the gamma ramp, and depth as bytes); after editing it,
`python scripts/gen_blit_blobs.py <dxc.exe>` rewrites `src/rl_blit_blobs.h`.

## Run

```sh
out/build/win-amd64-release/rally.exe --game_data_root=extracted
```

This draws with the native renderer; add `--gpu_plugin=xenos` for the
emulated one. A copy of the executable with the game data in an `assets`
folder beside it runs with no arguments.

### First start without the game in place: the set-up window

`rally.exe` started with no game to play (no `--game_data_root`, nothing in
`assets` beside it, and no `[Storage] game_path` in `rally.ini`) opens the
set-up window instead, daytona_recomp's (`src/launcher/`). It takes the
player's own copy in any of these forms, recognised by what the files hold,
not by their names:

- the package itself (the LIVE file with the long hexadecimal name), or a
  folder holding it, such as the `58410AC2\000D0000` folders copied off the
  console;
- a folder the package was unpacked to (one holding `default.xex`);
- a zip / 7z / rar file holding either (opened with Windows' own `tar.exe`);
- the same, dropped into a `gamedata` folder beside `rally.exe`.

Install unpacks the package (in C++, `src/rl_prepare.cpp`: the reader
`extract_game.py` uses) into `assets` beside the executable, checks that
`default.xex` is the one this build was recompiled from (the SHA-1 that
CMake takes from `assets/default.xex` at configure time), and starts the
game. "Play from where it is" copies nothing and writes the folder into
`rally.ini` `[Storage] game_path`. It also opens for `--rally_setup`, and
when the folder `game_path` names is gone.

Without the window:

```sh
rally.exe --prepare --game=<package> --data_root=<folder>
rally.exe --data_root=<folder>
```

The first unpacks into `<folder>/game` and checks it, printing
`progress <0-1> <text>` lines and `error: <reason>` (exit code 1) when it
cannot; the second plays from there, with `rally.ini`, `cache` and the saves
(`saves`) in that folder too (the logs stay beside the executable).

Test switches: `--rally_setup_source=<file or folder>` installs from it with
no clicks and plays (`--rally_setup_no_copy` plays it from where it is);
`RL_SETUP_STAY=1` stays on the result page after a scripted set-up that
worked; `RL_SETUP_FREE_BYTES=<n>` pretends the disk has that much room;
`RL_SETUP_INPUT_LOG=1` logs the window's mouse clicks.

The keyboard drives as in daytona_recomp: steer with Left / Right or A / D,
accelerate with Up or W, brake with Down or S; Space (or 2) is A, Backspace
(or 4) is B, Return or Escape is Start. Every key can be changed in F4. A
steering wheel is left alone unless `[Wheel] enabled = true` is in `rally.ini`
(or the "wheel" row in F4 is ticked and saved): this port has not been tried
with one yet.
