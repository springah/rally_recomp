# Releasing SEGA Rally Online Arcade (Windows)

How a Windows zip is cut, checked and handed over. The kit is daytona_recomp's
(its `PORTS.md`, "Build & stage" and "Releases"), adapted: `scripts/stage_release.ps1`
stages the zip and refuses anything that must not ship, and
`scripts/gen_third_party_notices.sh` writes `THIRD-PARTY-NOTICES.txt`. Nothing
here uploads, tags or publishes; those are separate steps, by hand.

Windows only for now. There is no Linux / AppImage kit.

`rally.exe --update` and the set-up window's "Check for updates" install from
these releases (`ports_menu`'s updater, set up in `src/rl_updates.cpp`), so the names matter: a tag
`vX.Y.Z`, with the zip and its `.sha256` attached exactly as the staging script
names them. A pre-release is not offered to players.

## What a release zip holds

`SEGA-Rally-Online-Arcade-PC-v<version>.zip`, one root folder of the same name:

| File | From |
|------|------|
| `rally.exe` | the `win-amd64-release` build (one exe: the SDK runtime, the native renderer and the shader translator are linked in; not the SDK's emulated GPU, which is for developers' builds; `RALLY_STATIC_RUNTIME` ON, the default) |
| `dxcompiler.dll`, and `dxil.dll` with a release before 1.8.2505 | Microsoft's DirectX Shader Compiler release, unchanged (`-DxcDir`) |
| `RUN.txt` | [`docs/RUN.release.txt`](docs/RUN.release.txt), the player's instructions |
| `THIRD-PARTY-NOTICES.txt` | the repo's [`THIRD-PARTY-NOTICES.txt`](THIRD-PARTY-NOTICES.txt) with the DXC release's licence files appended |
| `recomplauncher.json` | the repo's [`recomplauncher.json`](recomplauncher.json): how a launcher (RecompLauncher) sets the game up and starts it. It is read from the download, so a change to it reaches players with the next release only |
| `assets/PUT_GAME_FILES_HERE.txt` | written by the script; the folder is otherwise empty |

Never in it: game data of any kind (`assets/`, `extracted/`, `generated/`, the
package, `default.xex`), `rally.ini` (the game writes its own at the first
start), `cache/` and `rally_shaders.bin` (made from the game's data: never
share it), `rl_shaders/`, logs, `rally.map`, saves. The script refuses all of
them by name, and refuses any file that holds a user folder or this machine's
user name.

## The DirectX Shader Compiler and its licence files

The game translates its shaders on the player's PC at the first start
(`src/rl_shader_build.cpp`), so the zip carries Microsoft's compiler. It must be
the one from an official DirectXShaderCompiler release, and that release's licence
must ship with it.

Direct3D 12 takes signed shaders only, and that is where the releases differ:

| DXC release | Signs with | The zip gets | Licence |
|---|---|---|---|
| before 1.8.2505 | `dxil.dll` | `dxcompiler.dll` and `dxil.dll` | LLVM for the first; **Microsoft's own terms** for `dxil.dll`, which ask users to agree to terms that protect Microsoft |
| 1.8.2505 and later | itself; a `dxil.dll` it can reach is loaded, but not needed | `dxcompiler.dll` alone | LLVM |

(1.8.2502 signs by itself too, but still uses a `dxil.dll` it finds. The staging
script treats it as an older one.) The staging script goes by the version in
`dxcompiler.dll`. The game makes one small shader at the start, goes by whether that
was signed, and logs how. Shaders a player already has are kept when the compiler
changes.

**The release to use is DXC v1.8.2505.1** (July 2025), whose `dxcompiler.dll` calls
itself 1.8.2505.32 and is signed by Microsoft. `dxil.dll` is neither needed nor
shipped. The copy in `thirdparty/dxc-bin` of a XenosRecomp checkout is an older one
and has no licence file, so it cannot be used for a release.

1. From https://github.com/microsoft/DirectXShaderCompiler/releases, take the
   Windows zip of release v1.8.2505.1 (`dxc_2025_07_14.zip`, 26,505,604 bytes, sha256
   `9ad895a6b039e3a8f8c22a1009f866800b840a74b50db9218d13319e215ea8a4`) and unpack it
   into a folder of its own, outside the repository.
2. It holds `bin\x64\dxcompiler.dll` and, at its top, the licence files. The table in
   its `ReleaseNotes.md` says which is for which file: `LICENSE-LLVM.txt` is the one for
   `dxcompiler.dll`, and the script insists on it.
3. Pass that folder as `-DxcDir`. The script checks that what ships is
   Microsoft-signed and from one release, and appends the licence files to
   the zip's `THIRD-PARTY-NOTICES.txt`: all three, or from 1.8.2505 on
   `LICENSE-LLVM.txt` alone.

Before a newer DXC release ships, run the game with its `dxcompiler.dll`, no
`dxil.dll` anywhere and no `cache\`: every shader prepared, and the pictures
compared with those of the last one.

## Step by step

1. **Version.** Set it in `CMakeLists.txt`: `project(rally VERSION X.Y.Z ...)`.
   It goes into the window title (`SEGA Rally Online Arcade vX.Y.Z`) and the
   exe's version information (`src/rally.rc.in`). The stage script never
   changes it; it refuses when the version asked for, `CMakeLists.txt`, the
   build tree and the exe disagree.
2. **Submodule pins.** The `thirdparty/rexglue-sdk`, `thirdparty/plume` and
   `thirdparty/ports_menu` commits must be pushed where a public clone reaches them
   (the LGPL offer in the notices points there).
3. **Build.** `.\build.ps1` (or `scripts\incbuild.ps1` after a small change) builds
   `out\build\win-amd64-release\`. A release build is that preset with
   `RALLY_STATIC_RUNTIME` ON (the default); no other option is needed. If the folder
   was last configured with `RECOMP_TEST_HOOKS` or `RALLY_EMULATED_GPU`
   (`BUILDING.md`), turn them off first: the stage script refuses such an exe. The SDK's commit id goes into the exe when
   CMake configures: after a pin move, run `cmake --preset win-amd64-release` first.
4. **Notices.** After any submodule move, regenerate and commit:

   ```sh
   bash scripts/gen_third_party_notices.sh > THIRD-PARTY-NOTICES.txt
   ```

   The stage script refuses when the committed file differs from a fresh run.
5. **Stage.**

   ```powershell
   .\scripts\stage_release.ps1 X.Y.Z -DxcDir <the unpacked DXC release>
   ```

   It writes `out\release\SEGA-Rally-Online-Arcade-PC-vX.Y.Z\`, the `.zip` and
   `.zip.sha256`, then unzips the zip and boots it for 40 s against
   `extracted\` (window title, log without errors, and the shader file built
   from the bundle's own compiler). `-SkipBoot` skips that; `-BootGameData`
   names another game folder. `-TestWithoutDxcLicences` stages without the
   licence files for a test of the kit only: the result is named
   `...-NOT-FOR-RELEASE` and must never be published.

   The checkout has to be exactly one commit: the script refuses when anything is
   changed or added, or a submodule is not at the recorded commit. It writes that
   commit's id into `SEGA-Rally-Online-Arcade-PC-vX.Y.Z.commit.txt`, beside the zip
   and not in it. A new commit means building and staging again, also when it changed
   documents only: every build writes its commit into `rally.exe` (a few seconds,
   `scripts\write_commit.cmake`; it is also in the log), and the script refuses an exe
   from another commit or from a changed checkout. What no commit vouches for is
   `generated\`: the recompiled game code is not in git. For a try,
   `-Rehearsal` stages all the same; the zip is then named
   `SEGA Rally Online Arcade PC REHEARSAL DO NOT UPLOAD`.
6. **Hand checks before publishing** (about ten minutes):
   - Unzip the zip into a new folder (not the build tree) and start `rally.exe`
     with nothing else in it: the set-up window opens. Install from your own
     package; the boot screens show "Preparing shaders: n of m"; the game
     reaches the title.
   - On a fresh save folder the game asks about brightness after Start: answer
     it, reach a race, drive, and listen.
   - F4, and Start+Back on a pad, open and close the settings menu; a change made
     there is in `rally.ini` once it has closed. The race goes on behind it.
     F11 switches fullscreen. A pad and the keyboard both drive.
   - Bring the "Known" lists in `README.md` and `docs/RUN.release.txt` up to
     date. They say what runs and what is known to be missing, never who tried
     what or how.
   - Quit and start again: it goes straight into the game, no shader notice.
   - Move the `.dll` files to another folder and delete `cache\`: a message box
     says that the shader compiler is missing and the game ends. Put them back. (Do not
     rename them to `.old` on the spot: that is the updater's own mark for a file
     an update moved aside. One that is on its list it puts back or removes at the
     next start, and the next update replaces any.)
   - Read `RUN.txt` and `THIRD-PARTY-NOTICES.txt` in the zip once more (the
     DXC licence texts are at the end of the notices).
   - Compare the zip's file list with the previous release's, if there is one,
     and account for every difference.
   - Look at the exe's icon in Explorer: the game's own icon (see below).
7. **Publish** (by hand): tag the commit named in the `.commit.txt` file (by its id,
   not whatever is checked out), make a GitHub Release as a draft, attach the zip and
   its `.sha256`, look at it, publish it. Once published an asset is public, so every
   check above comes first.

## Icon

`src/rally.rc.in` embeds `src/rally.ico` when that file exists at configure
time (`CMakeLists.txt` sets `RALLY_ICON_LINE`). The file is made from the
game's own `gameicon.PNG` (64x64, in the extracted `Resources\DATA\Rally`
folder) by `scripts\make_icon.ps1`, which writes 16, 24, 32, 48 and 64 pixel
32-bit entries and a 256 pixel PNG entry:

    powershell -NoProfile -ExecutionPolicy Bypass -File scripts\make_icon.ps1 -Source extracted\Resources\DATA\Rally\gameicon.PNG

After changing the file, reconfigure and rebuild. If the file is missing at
configure time the exe has Windows' default icon and the stage script warns.
