# SEGA Rally Online Arcade ReXGlue Recompilation

**SEGA Rally Online Arcade** (Xbox 360 / XBLA, 2011) recompiled to run natively
on Windows, built on the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk),
the same way as [daytona_recomp](https://github.com/springah/daytona_recomp).
The whole game is drawn by a native renderer (D3D12 or Vulkan) instead of GPU
emulation. No game files are included: you bring your own copy.

![A race on the Tropical stage in a 21:9 window](docs/race-21x9.jpg)

> **Status: early.** The game builds, starts, and plays: the title screen, the
> menus, races on the Tropical, Canyon and Alpine stages in Quick Race, Time
> Attack, and Classic on the Desert stage have been driven by a scripted pad
> and draw correctly, and the attract loop runs through its demos. Everything so
> far was done by test scripts and looked at in pictures. **Not tried yet, by
> anybody:** playing it by hand, with a real controller, keyboard, mouse or
> steering wheel; the settings menu by hand; the sound by ear (test runs were
> muted, and some logged a few short gaps in the sound); an achievement that was
> really earned; an update by hand (a script did the first one); a whole
> Championship; the Lakeside stage; races of two or more players; Linux and the Steam Deck.
> The first release was 0.1.0, of 26 December 2026. What is released is on the
> [Releases page](https://github.com/springah/rally_recomp/releases), for Windows.
> No release was tried by hand before it came out: **testers wanted**, please open an
> [issue](https://github.com/springah/rally_recomp/issues) with what you find.

> **Built with heavy use of AI coding tools.** A hobby project: expect rough
> edges. No warranty.

## The native renderer

A plain ReXGlue port draws through the SDK's emulated Xbox 360 GPU. This one
does not: the game's own Direct3D calls are taken over and drawn directly with
D3D12 or Vulkan, through [plume](https://github.com/renderbag/plume), and the
game's shaders are translated once, on your machine, at the first start. The
picture features below rest on it.

| Feature | Status |
|---------|--------|
| Native renderer (D3D12 / Vulkan), no GPU emulation | Done |
| Any window size, fullscreen (F11) | Done |
| Render above 720p (`internal_resolution_scale`, or follow the window) | Done |
| Antialiasing of the 3D picture, 2x, 4x (as on the console) or 8x; off by default (`antialiasing`) | Built; run by script only |
| Ultrawide: a wider picture, not a stretched one (`aspect_ratio`), with the HUD and menus kept in proportion, and the race HUD at the edges of the screen if you like (`hud_position`) | Done |
| More than 60 pictures a second in the menus and more than 30 in a race, with the game still running at its proper speed (`refresh_rate = display`) | Done |
| Anisotropic texture filtering | Done |
| In-game settings menu for keyboard, pad and mouse (F4 or Start+Back), and `rally.ini` | Built; run by script only |
| Stick tuning: the dead zone (`stick_dead_zone`) and how fast the steering follows the stick (`stick_speed`) | Built; run by script only |
| Steering wheels with force feedback: found by themselves, with pages in the settings to set axes and buttons by moving them. Once you turn a wheel in a race it steers instead of a gamepad; one nobody touches changes nothing | Built; run by script with stand-in wheels. One player has tried a real one (T300RS, with 0.1.0): all worked but the force in a race; reports are welcome ([what to try](docs/WHEEL_TESTING.md)) |
| The game's achievements: a list (F7) and a notice when one is unlocked | Built; run by script only |
| Check for a newer version, from the settings or `rally.exe --update` | Built; a script updated 0.1.0 to 0.1.1 from the real release, settings and saves kept. Nobody has done it by hand yet |
| First start with no developer steps: a set-up window unpacks your own copy | Done |
| Steam Deck / Linux | Not yet: Windows first |

It is the only renderer in a release ([how it was built](docs/NOTES_native_renderer_plan.md)).
The SDK's emulated GPU, the reference it is checked against, is a build option for
developers ([BUILDING.md](BUILDING.md)).

## Build

On Windows, with your own package:

```powershell
.\build.ps1 -GameSource "D:\path\to\your\content\package" -Run
```

The SDK, the renderer's library and the settings menu
([ports_menu](https://github.com/springah/ports_menu)) are submodules:
`git submodule update --init --recursive` brings them, or `build.ps1` does.

[BUILDING.md](BUILDING.md) has the prerequisites, the game files and the steps
by hand.

## What it needs

Windows 10 or 11 (64 bit), a graphics card with Direct3D 12 or Vulkan, a
processor with AVX2 (most from 2013 to 2015 on; not every Pentium or Celeron;
without it the game will not start), about 1.5 GB of space, and your own copy of
the game. Everything so far ran on Windows 11; nobody has tried Windows 10 yet.

## First start

Started with no game in place, `rally.exe` opens a set-up window that asks
for your copy of the game: the package copied off your console (the file with
a long hexadecimal name), a folder it was unpacked to, or a zip / 7z / rar
holding either. It checks that it is this game and the version the program
was made for, unpacks it into the `assets` folder beside `rally.exe`, and
starts the game; later starts go straight in. No Python is needed for this.
Launchers can do the same without the window:
`rally.exe --prepare --game=<package> --data_root=<folder>`, then
`rally.exe --data_root=<folder>` ([BUILDING.md](BUILDING.md#first-start-without-the-game-in-place-the-set-up-window));
[`recomplauncher.json`](recomplauncher.json) in the download tells RecompLauncher how.

## Credits

- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk): Xbox 360 runtime and recompiler (Xenia-derived)
- [Xenia](https://github.com/xenia-project): the emulator ReXGlue's runtime is rooted in
- [plume](https://github.com/renderbag/plume): the render interface the native renderer is written against
- [XenosRecomp](https://github.com/hedge-dev/XenosRecomp): the shader translator the native renderer builds on

## Legal

SEGA Rally Online Arcade, and all of its code, data, audio and artwork, are the
property of SEGA. This project is not affiliated with, endorsed by, or connected
to SEGA in any way.

- **No game data is distributed.** No content package, no game executable, no
  textures, no audio, no artwork off the console. The port is inert without a
  package you provide. The only game-derived files in this repository are the
  application icon, for identification, and one screenshot of the port running,
  to show what it does.
- **The recompiled C++ is produced on your machine, from your own package.** It
  is a translation of SEGA's executable code, so it belongs to you no more than
  the game does. Don't redistribute it.

The port's own code is under the [BSD 3-Clause licence](LICENSE).

Third-party code in this repository keeps its own licence: the ReXGlue SDK
(`thirdparty/rexglue-sdk`), plume (`thirdparty/plume`, MIT), the shader
translator of XenosRecomp (`thirdparty/xenosrecomp`, MIT, Copyright 2025
hedge-dev and contributors), the DirectX Shader Compiler's interface headers
(`thirdparty/dxc/inc`, University of Illinois Open Source License, Copyright
Microsoft Corporation), smol-v
(`thirdparty/smol-v`, MIT or public domain), the settings menu
(`thirdparty/ports_menu`, BSD 3-Clause) with the Noto Sans font in it (SIL Open
Font License 1.1, Copyright 2022 The Noto Project Authors,
https://github.com/notofonts/latin-greek-cyrillic), and the changes to
XenosRecomp in `tools/xenosrecomp-rally.patch` (XenosRecomp is MIT).
