<#
.SYNOPSIS
    Stages the public Windows zip of SEGA Rally Online Arcade (recompiled) from the release
    build, checks it against the shipping rules, and boots it.

.DESCRIPTION
    Input: the win-amd64-release build tree (rally.exe: one executable, the SDK runtime and
    the native renderer are linked into it), and a folder holding Microsoft's DirectX Shader
    Compiler (dxcompiler.dll; before release 1.8.2505 with dxil.dll) together with the
    licence files of the DXC release it came from (-DxcDir).
    Output, under -OutDir (default out\release\, git-ignored):
      <bundle>-v<Version>\       the staged folder
      <bundle>-v<Version>.zip    one root folder, forward slashes, text files CRLF
      <bundle>-v<Version>.zip.sha256
      <bundle>-v<Version>.commit.txt   the commit it was staged from: what the tag has to name

    The bundle holds: rally.exe, dxcompiler.dll, dxil.dll (only with a DXC release before
    1.8.2505, which cannot sign shaders without it), RUN.txt (docs\RUN.release.txt),
    THIRD-PARTY-NOTICES.txt (the repo's, with the DXC release's licence texts appended),
    recomplauncher.json (how a launcher sets the game up), assets\PUT_GAME_FILES_HERE.txt.
    Nothing else goes in: no game data (assets\, extracted\, generated\, packages), no
    rally.ini (the game writes its own at the first start), no log, no cache, no shader
    file, no link map.

    It refuses unless -Version matches project() in CMakeLists.txt, the build tree's
    CMakeCache.txt and the version stamped into the exe; the build tree is a Release build
    (optimised, no assertions: asked of its options and of the exe) of this checkout against the pinned SDK and ports_menu submodules, without
    RECOMP_TEST_HOOKS and without RALLY_EMULATED_GPU (asked of its options and of the
    exe); nothing in the checkout is changed or added and every submodule is
    at the recorded commit, unchanged; the exe was built from that commit; the exe is not
    running;
    THIRD-PARTY-NOTICES.txt is what scripts\gen_third_party_notices.sh writes now; the DXC
    files are Microsoft-signed, from one DXC release, and their licence files are there;
    nothing of the SDK's GPL disassembler is in the exe;
    the staged tree is exactly the allow-list; nothing in it is named like a game file, an
    ini, a log, a cache or a shader file; no user folder (or, for the binaries, the build
    folder) of this machine is recorded in anything that ships; and every DLL the staged
    binaries import is staged or part of Windows. It then re-reads the zip and boots the
    unzipped copy (no game data inside): alive and responding after -BootSeconds, window
    title carries the version, no [error]/[critical] line in the log.

    Adapted from daytona_recomp's scripts\stage_release.ps1 (same checks, layout and
    naming). The differences: the DXC DLLs and their licences, no ini, no extractor,
    and the extra name checks.

    It makes no release, tag or upload; attaching the zip is a separate step.

.PARAMETER Version
    The version to name the zip after: the one in CMakeLists.txt, optionally with
    a suffix (0.1.0-rc1).

.PARAMETER DxcDir
    A folder holding dxcompiler.dll, and dxil.dll before release 1.8.2505 (directly, or
    in bin\x64\ as in Microsoft's DirectXShaderCompiler release zip) and the licence files of that
    release (see -DxcLicenseFiles), directly in the folder. Required.

.PARAMETER DxcLicenseFiles
    The names of the DXC release's licence files, looked for directly in -DxcDir.
    Default: LICENSE-LLVM.txt, LICENSE-MIT.txt, LICENSE-MS.txt; from DXC 1.8.2505 on,
    where dxcompiler.dll ships alone, LICENSE-LLVM.txt.

.PARAMETER BuildDir
    The build tree, relative to the repo root unless rooted.

.PARAMETER OutDir
    Where the stage folder, zip and .sha256 go. Inside the repo it must be git-ignored.

.PARAMETER BootGameData
    A game data folder (holds default.xex) for the boot check; it is read, never
    copied into the bundle. Default: the repo's extracted folder.

.PARAMETER BootSeconds
    How long the boot check lets the game run before it judges it. Default 40.

.PARAMETER SkipBoot
    Do not boot the staged copy (no game data on this machine).

.PARAMETER AllowBuildPaths
    Do not refuse when the binaries record the build folder (a build without
    -ffile-prefix-map). User folders are refused regardless.

.PARAMETER Rehearsal
    Stage also when the checkout is not exactly one commit, and say what is different.
    The zip and its folder are named "SEGA Rally Online Arcade PC REHEARSAL DO NOT UPLOAD".

.PARAMETER TestWithoutDxcLicences
    For a test of the kit only: stage even though the DXC licence files are missing.
    The bundle is then named <bundle>-v<Version>-NOT-FOR-RELEASE, holds a
    NOT-FOR-RELEASE.txt, and its notices say the DXC texts are missing. Never publish it.

.EXAMPLE
    .\scripts\stage_release.ps1 0.1.0 -DxcDir D:\dxc_2024_07_31
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)][string]$Version,
    [Parameter(Mandatory = $true)][string]$DxcDir,
    [string[]]$DxcLicenseFiles = @('LICENSE-LLVM.txt', 'LICENSE-MIT.txt', 'LICENSE-MS.txt'),
    [string]$BuildDir = 'out\build\win-amd64-release',
    [string]$OutDir = 'out\release',
    [string]$BootGameData = '',
    [int]$BootSeconds = 40,
    [switch]$SkipBoot,
    [switch]$AllowBuildPaths,
    [switch]$Rehearsal,
    [switch]$TestWithoutDxcLicences
)

# ===================== PER-GAME BLOCK ========================================

$GameId      = 'rally'                       # project(<id> VERSION ...), <id>.ini
$GameExe     = 'rally.exe'
$GameName    = 'SEGA Rally Online Arcade'    # the placeholder text in assets\
$BundleName  = 'SEGA-Rally-Online-Arcade-PC' # <BundleName>-v<Version>\ and .zip
$RehearsalName = 'SEGA Rally Online Arcade PC' # -Rehearsal: "<this> REHEARSAL DO NOT UPLOAD", which the updater does not know
$TitleStamp  = 'SEGA Rally Online Arcade v'  # window-title stamp compiled into the exe, before the version
$DataRoot    = 'extracted'                   # --game_data_root for the boot check, relative to the repo root
$LogPrefix   = 'rally_'                      # logs\<prefix>NNN.log next to the exe
# From the build tree, in this order. This is the whole list of binaries built here.
$BuildFiles  = @('rally.exe')
# Microsoft's shader compiler, from -DxcDir; the runtime loads both by name
# (src\rl_shader_build.cpp: LoadLibraryW), so no import table names them.
$PluginDlls  = @('dxcompiler.dll', 'dxil.dll')
$DxcAloneFrom = '1.8.2505'                   # from this DXC release on without dxil.dll
# Other files, repo path -> name in the bundle (all converted to CRLF).
$RepoFiles   = [ordered]@{
    'docs\RUN.release.txt' = 'RUN.txt'
    'recomplauncher.json'  = 'recomplauncher.json'   # a launcher reads it from the download, not from the repo
}
# Names from the SDK's GPL disassembler that must not be in the exe (all four are in the SDK's own rexglue.exe).
$GplNames    = @('bdnzflrl+', 'evmhogsmiaa', 'nmacchwso.', 'addme64o')
# An assertion's text, UTF-16 in an exe that was built without NDEBUG, and the source file it stands in.
$AssertText  = '!instr.const0Relative && !instr.const1Relative'
$AssertFile  = 'thirdparty\xenosrecomp\shader_recompiler.cpp'
# A log line that only a build with the SDK's emulated GPU has (RALLY_EMULATED_GPU), and the source file it stands in.
$EmulatedText = 'drawn by the emulated renderer, not the native one'
$EmulatedFile = 'src\main.cpp'
$Placeholder = $true                       # assets\PUT_GAME_FILES_HERE.txt (the folder stays empty)
# [error] log lines every run of this game writes, which the boot check names but
# does not refuse (regular expressions). The game asks for "\Device" once at its
# start; every run from the build tree logs it too (checked 2026-12-22).
$KnownLogErrors = @('\[fs\] .*ResolvePath\(\\Device\) failed - device not found')
# ===================== END OF PER-GAME BLOCK =================================

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot

# A Unix tool set that puts itself FIRST on the PATH (devkitPro's installer
# does) hides Windows' own cmd and git from this script: its folders go to the
# end of this process's PATH. Same function as in build.ps1.
function Move-UnixToolsLast {
    $parts = @($env:Path -split ';' | Where-Object { $_ })
    $unix = @($parts | Where-Object {
        $_ -match '(?i)\\(msys2|msys64|msys32|cygwin|cygwin64)\\usr\\bin\\?$' -or $_ -match '(?i)\\devkitPro\\'
    })
    if ($unix.Count -eq 0) { return }
    $env:Path = (@($parts | Where-Object { $unix -notcontains $_ }) + $unix) -join ';'
}
Move-UnixToolsLast

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
if (-not ('RallyStageUtil' -as [type])) {
    Add-Type -Language CSharp -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;

public static class RallyStageUtil
{
    static uint U32(byte[] b, int o) { return BitConverter.ToUInt32(b, o); }
    static ushort U16(byte[] b, int o) { return BitConverter.ToUInt16(b, o); }

    static int RvaToOffset(byte[] b, int secTab, int nsec, uint rva)
    {
        for (int i = 0; i < nsec; i++)
        {
            int s = secTab + i * 40;
            uint vsize = U32(b, s + 8), va = U32(b, s + 12), raw = U32(b, s + 16), ptr = U32(b, s + 20);
            uint span = Math.Max(vsize, raw);
            if (rva >= va && rva < va + span) return (int)(rva - va + ptr);
        }
        throw new Exception("RVA " + rva + " is in no section");
    }

    static string CStr(byte[] b, int o)
    {
        int e = o;
        while (e < b.Length && b[e] != 0) e++;
        return System.Text.Encoding.ASCII.GetString(b, o, e - o);
    }

    static void Header(byte[] b, string path, out int secTab, out int nsec, out int dd)
    {
        if (b.Length < 0x40 || b[0] != 'M' || b[1] != 'Z') throw new Exception("not a PE file: " + path);
        int pe = (int)U32(b, 0x3C);
        if (U32(b, pe) != 0x4550) throw new Exception("no PE signature: " + path);
        nsec = U16(b, pe + 6);
        int optSize = U16(b, pe + 20);
        int opt = pe + 24;
        dd = U16(b, opt) == 0x20b ? opt + 112 : opt + 96;
        secTab = opt + optSize;
    }

    // The DLL names a PE file imports (import table + delay-load table).
    public static string[] Imports(string path)
    {
        byte[] b = File.ReadAllBytes(path);
        int secTab, nsec, dd;
        Header(b, path, out secTab, out nsec, out dd);
        var names = new List<string>();
        uint imp = U32(b, dd + 1 * 8);
        if (imp != 0)
        {
            for (int p = RvaToOffset(b, secTab, nsec, imp); ; p += 20)
            {
                uint n = U32(b, p + 12);
                if (n == 0) break;
                names.Add(CStr(b, RvaToOffset(b, secTab, nsec, n)));
            }
        }
        uint del = U32(b, dd + 13 * 8);
        if (del != 0)
        {
            for (int p = RvaToOffset(b, secTab, nsec, del); ; p += 32)
            {
                uint n = U32(b, p + 4);
                if (n == 0) break;
                names.Add(CStr(b, RvaToOffset(b, secTab, nsec, n)));
            }
        }
        return names.ToArray();
    }

    // True when the PE file's resources hold an icon group (RT_GROUP_ICON = 14).
    public static bool HasIcon(string path)
    {
        byte[] b = File.ReadAllBytes(path);
        int secTab, nsec, dd;
        Header(b, path, out secTab, out nsec, out dd);
        uint res = U32(b, dd + 2 * 8);
        if (res == 0) return false;
        int r = RvaToOffset(b, secTab, nsec, res);
        int named = U16(b, r + 12), ids = U16(b, r + 14);
        for (int i = 0; i < named + ids; i++)
        {
            uint id = U32(b, r + 16 + i * 8);
            if ((id & 0x80000000u) == 0 && id == 14) return true;
        }
        return false;
    }

    // LF -> CRLF (a CRLF stays one CRLF), byte for byte: no encoding is assumed.
    public static byte[] Crlf(byte[] b)
    {
        var ms = new MemoryStream(b.Length + b.Length / 16 + 16);
        for (int i = 0; i < b.Length; i++)
        {
            if (b[i] == 10 && (i == 0 || b[i - 1] != 13)) ms.WriteByte(13);
            ms.WriteByte(b[i]);
        }
        return ms.ToArray();
    }

    // True when the file holds a line feed that no carriage return precedes.
    public static bool HasBareLf(byte[] b)
    {
        for (int i = 0; i < b.Length; i++)
            if (b[i] == 10 && (i == 0 || b[i - 1] != 13)) return true;
        return false;
    }
}
'@
}

# ---------------------------------------------------------------- helpers ---

function Step([string]$m) { Write-Host "== $m" -ForegroundColor Cyan }
function Info([string]$m) { Write-Host "   $m" }
function Warn([string]$m) { Write-Host "   WARNING: $m" -ForegroundColor Yellow }
function Fail([string]$m) { throw "REFUSED: $m" }

function Resolve-Under([string]$p) {
    if (-not [System.IO.Path]::IsPathRooted($p)) { $p = Join-Path $Root $p }
    return [System.IO.Path]::GetFullPath($p)
}
function Slash([string]$p) { return ($p -replace '\\', '/').TrimEnd('/') }
function Latin1([byte[]]$b) { return [System.Text.Encoding]::GetEncoding(28591).GetString($b) }

function Get-CacheValue([string]$cache, [string]$name) {
    $m = [regex]::Match($cache, '(?m)^' + [regex]::Escape($name) + ':[A-Z]+=(.*?)\r?$')
    if ($m.Success) { return $m.Groups[1].Value }
    return $null
}

# Processes called <name> that run from inside this checkout (the build tree or a
# stage), or from the output folder.
function Get-OwnProcesses([string]$exeName, [string[]]$under) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($exeName)
    $found = @()
    foreach ($p in @(Get-Process -Name $name -ErrorAction SilentlyContinue)) {
        $path = $null
        try { $path = $p.Path } catch { }
        if (-not $path) { continue }
        foreach ($u in $under) {
            if ((Slash $path).StartsWith((Slash $u) + '/', [System.StringComparison]::OrdinalIgnoreCase)) { $found += $p; break }
        }
    }
    return $found
}

# Text that ships in the Windows zip is CRLF (Notepad).
function Copy-AsCrlf([string]$src, [string]$dst) {
    $b = [System.IO.File]::ReadAllBytes($src)
    if ($b.Length -ge 3 -and $b[0] -eq 0xEF -and $b[1] -eq 0xBB -and $b[2] -eq 0xBF) { Fail "$src starts with a UTF-8 byte order mark" }
    [System.IO.File]::WriteAllBytes($dst, [RallyStageUtil]::Crlf($b))
}

# Matches in the bytes as Latin-1 and as UTF-16LE at both byte alignments.
function Find-Rx([System.Text.RegularExpressions.Regex]$rx, [byte[]]$b) {
    $hit = $rx.Match((Latin1 $b))
    if ($hit.Success) { return $hit.Value }
    $even = $b.Length - ($b.Length % 2)
    $hit = $rx.Match([System.Text.Encoding]::Unicode.GetString($b, 0, $even))
    if ($hit.Success) { return $hit.Value }
    if ($b.Length -gt 1) {
        $odd = ($b.Length - 1) - (($b.Length - 1) % 2)
        $hit = $rx.Match([System.Text.Encoding]::Unicode.GetString($b, 1, $odd))
        if ($hit.Success) { return $hit.Value }
    }
    return $null
}
# The commit the checkout is at. Refuses (a rehearsal: says so) when the checkout is not exactly that commit.
function Get-Checkout {
    $id = [string](& git -C $Root rev-parse --verify HEAD)
    if ($LASTEXITCODE -ne 0 -or $id -notmatch '^[0-9a-f]{40}$') { Fail 'git cannot say which commit this checkout is at' }
    $wrong = @()
    $changed = @(& git -C $Root status --porcelain --ignore-submodules=all)
    if ($LASTEXITCODE -ne 0) { Fail 'git status failed' }
    if ($changed.Count -gt 0) { $wrong += "the checkout has changes that are in no commit: $($changed -join ', ')" }
    foreach ($line in @(& git -C $Root submodule status --recursive)) {
        if ($line.StartsWith('+') -or $line.StartsWith('U')) { $wrong += "a submodule is not at the recorded commit: $line" }
    }
    foreach ($sub in 'thirdparty/rexglue-sdk', 'thirdparty/ports_menu', 'thirdparty/plume') {
        $at = [string](& git -C $Root submodule status -- $sub)
        if ($LASTEXITCODE -ne 0 -or $at -eq '' -or $at.StartsWith('-')) { $wrong += "$sub is not there (git submodule update --init --recursive)"; continue }
        $dirt = @(& git -C (Join-Path $Root $sub) status --porcelain)
        if ($LASTEXITCODE -ne 0 -or $dirt.Count -gt 0) { $wrong += "$sub has changes: $($dirt -join ', ')" }
    }
    if ($wrong.Count -gt 0) {
        if (-not $Rehearsal) { Fail "$($wrong -join '; ') (commit or put back, rebuild, then stage; -Rehearsal stages all the same, under a name nobody uploads)" }
        foreach ($w in $wrong) { Warn $w }
    }
    return $id
}

# A user folder of whoever built the binaries, or this machine's user name as a
# folder of a path: none of these may ship.
$UserPathRx = New-Object System.Text.RegularExpressions.Regex('[A-Za-z]:[\\/]+Users[\\/]|/Users/[^/\s]+/|/home/[^/\s]+/', 'IgnoreCase')
$UserNameRx = $null
if ($env:USERNAME -and $env:USERNAME.Length -ge 3) {
    $UserNameRx = New-Object System.Text.RegularExpressions.Regex('[\\/]' + [regex]::Escape($env:USERNAME) + '[\\/]', 'IgnoreCase')
}

# ------------------------------------------------------------ the checks ----

try {
    $startedAt = Get-Date
    $Build = Resolve-Under $BuildDir
    $Out = Resolve-Under $OutDir
    $Dxc = Resolve-Under $DxcDir
    $Name = "$BundleName-v$Version"
    if ($Rehearsal) { $Name = "$RehearsalName REHEARSAL DO NOT UPLOAD" }
    if ($TestWithoutDxcLicences) { $Name += '-NOT-FOR-RELEASE' }
    $Stage = Join-Path $Out $Name
    $Zip = Join-Path $Out "$Name.zip"
    $BootDir = Join-Path $Out '_boot'
    $ScratchDir = Join-Path $Out '_userdata'

    # --- the version: command line == CMakeLists.txt == build tree == exe ------
    Step 'version'
    if ($Version -notmatch '^[0-9]+(\.[0-9]+)+(-[0-9A-Za-z.]+)?$') { Fail "version '$Version' is not X.Y.Z or X.Y.Z-suffix" }
    $cml = [System.IO.File]::ReadAllText((Join-Path $Root 'CMakeLists.txt'))
    $m = [regex]::Match($cml, '(?m)^\s*project\(\s*' + [regex]::Escape($GameId) + '\s+VERSION\s+([0-9][0-9.]*)')
    if (-not $m.Success) { Fail "cannot read project($GameId VERSION ...) from $Root\CMakeLists.txt" }
    $TreeVer = $m.Groups[1].Value
    if ($Version -ne $TreeVer -and -not $Version.StartsWith("$TreeVer-")) {
        Fail "asked for $Version, but CMakeLists.txt says $TreeVer (change project($GameId VERSION ...), rebuild, then stage)"
    }
    Info "CMakeLists.txt project($GameId VERSION $TreeVer)"

    $exe = Join-Path $Build $GameExe
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { Fail "no $exe (build the win-amd64-release preset first)" }
    $cachePath = Join-Path $Build 'CMakeCache.txt'
    if (-not (Test-Path -LiteralPath $cachePath -PathType Leaf)) { Fail "no ${cachePath}: $Build is not a CMake build tree" }
    $cache = [System.IO.File]::ReadAllText($cachePath)

    # --- the build tree: a release build of THIS checkout ----------------------
    $bt = Get-CacheValue $cache 'CMAKE_BUILD_TYPE'
    if ($bt -ne 'Release') { Fail "$Build is a '$bt' build, not Release" }
    # The name alone says little: a configure that failed half-way can leave these options empty, and the build then
    # "works", unoptimised and with every assertion on.
    foreach ($o in 'CMAKE_C_FLAGS_RELEASE', 'CMAKE_CXX_FLAGS_RELEASE') {
        $flags = Get-CacheValue $cache $o
        $words = @("$flags" -split '\s+')
        $level = @($words | Where-Object { $_ -match '^[-/]O' }) | Select-Object -Last 1    # the last one counts
        if ($level -notmatch '^[-/]O[23]$' -or $words -notcontains '-DNDEBUG') {
            Fail "$Build has ${o}='$flags', not an optimised build without assertions (-O3 -DNDEBUG): delete that folder and build again with build.ps1"
        }
    }
    $home_ = Get-CacheValue $cache 'CMAKE_HOME_DIRECTORY'
    if (-not $home_ -or (Slash $home_) -ne (Slash $Root)) { Fail "$Build was configured for '$home_', not for $Root" }
    $cacheVer = Get-CacheValue $cache 'CMAKE_PROJECT_VERSION'
    if ($cacheVer -ne $TreeVer) { Fail "$Build was configured at version '$cacheVer', the tree is ${TreeVer}: reconfigure and rebuild" }
    $sdkDir = Get-CacheValue $cache 'REXSDK_DIR'
    if (-not $sdkDir -or (Slash $sdkDir) -ne ((Slash $Root) + '/thirdparty/rexglue-sdk')) {
        Fail "$Build builds against '$sdkDir', not the pinned thirdparty/rexglue-sdk submodule (reconfigure without -DREXSDK_DIR)"
    }
    $menuDir = Get-CacheValue $cache 'RALLY_PORTS_MENU_DIR'
    if (-not $menuDir -or (Slash $menuDir) -ne ((Slash $Root) + '/thirdparty/ports_menu')) {
        Fail "$Build builds against '$menuDir', not the pinned thirdparty/ports_menu submodule (reconfigure without -DRALLY_PORTS_MENU_DIR)"
    }
    # The zip has to be what one commit makes: nothing changed or added in the checkout, every submodule at the
    # recorded commit and unchanged. The commit's id is written beside the zip, for the tag.
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Fail 'no git on PATH: nothing can say which commit this is' }
    $Commit = Get-Checkout
    Info "commit $Commit$(if ($Rehearsal) { ' (a rehearsal: any difference is named above)' } else { ', nothing changed, the submodules at the recorded commits' })"
    $static = Get-CacheValue $cache 'RALLY_STATIC_RUNTIME'
    if ($static -notin 'ON', 'TRUE', '1') { Fail "$Build has RALLY_STATIC_RUNTIME=${static}: the bundle is one exe with the SDK runtime linked in (configure with it ON, the default)" }
    # The scripted checks' hooks: asked here, and looked for in the exe below, which may be older than the cache.
    $hooks = Get-CacheValue $cache 'RECOMP_TEST_HOOKS'
    if ($hooks -and $hooks -notin 'OFF', 'FALSE', 'NO', 'N', '0') { Fail "$Build has RECOMP_TEST_HOOKS=${hooks}: that is a build for the scripted checks (configure with -DRECOMP_TEST_HOOKS=OFF and rebuild it)" }
    # The SDK's emulated GPU, for developers: the same two questions.
    $emulated = Get-CacheValue $cache 'RALLY_EMULATED_GPU'
    if ($emulated -and $emulated -notin 'OFF', 'FALSE', 'NO', 'N', '0') { Fail "$Build has RALLY_EMULATED_GPU=${emulated}: that is a developer's build with the SDK's emulated GPU in it, a release has the native renderer only (configure with -DRALLY_EMULATED_GPU=OFF and rebuild it)" }
    Info "build tree: Release, RALLY_STATIC_RUNTIME on, configured at $cacheVer for this checkout, SDK and ports_menu = the submodules"

    # --- the exe: the version it was built with --------------------------------
    $exeBytes = [System.IO.File]::ReadAllBytes($exe)
    $exeText = Latin1 $exeBytes
    if ($exeText.Contains('RL_TEST_NO_RESIZE')) { Fail "$GameExe holds the scripted checks' hooks: configure with -DRECOMP_TEST_HOOKS=OFF and rebuild it" }
    # (Looked up in the source as well, like the assertion below.)
    $emulatedPath = Join-Path $Root $EmulatedFile
    if (-not (Test-Path -LiteralPath $emulatedPath -PathType Leaf) -or -not [System.IO.File]::ReadAllText($emulatedPath).Contains($EmulatedText)) {
        Fail "$EmulatedFile no longer holds '$EmulatedText': choose another text that only a build with RALLY_EMULATED_GPU has (`$EmulatedText and `$EmulatedFile in the per-game block)"
    }
    if ($exeText.Contains($EmulatedText)) { Fail "$GameExe has the SDK's emulated GPU in it: configure with -DRALLY_EMULATED_GPU=OFF and rebuild it" }
    # The exe may be older than the options above: the text of an assertion is in it only when it was built without NDEBUG.
    # (Looked up in the source as well: once it is worded differently there, not finding it in the exe would say nothing.)
    $assertPath = Join-Path $Root $AssertFile
    if (-not (Test-Path -LiteralPath $assertPath -PathType Leaf) -or -not [System.IO.File]::ReadAllText($assertPath).Contains("assert($AssertText)")) {
        Fail "$AssertFile no longer holds assert($AssertText): choose another assertion of a file that is in $GameExe (`$AssertText and `$AssertFile in the per-game block)"
    }
    if ($exeText.Contains(($AssertText.ToCharArray() -join "`0"))) { Fail "$GameExe was built with assertions on (no NDEBUG): delete $Build and build again with build.ps1" }
    $stamps = @([regex]::Matches($exeText, [regex]::Escape($TitleStamp) + '([0-9]+(?:\.[0-9]+)+)') | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)
    if ($stamps.Count -ne 1 -or $stamps[0] -ne $TreeVer) {
        Fail "$GameExe carries the title stamp '$($stamps -join ', ')' (looked for '$TitleStamp$TreeVer'): it is stale, rebuild it"
    }
    $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($exe)
    if ($fvi.ProductVersion -ne $TreeVer) { Fail "$GameExe's VERSIONINFO says '$($fvi.ProductVersion)', the tree is ${TreeVer}: rebuild it" }
    Info "$GameExe reports '$TitleStamp$($stamps[0])' (window title) and ProductVersion $($fvi.ProductVersion)"
    if ([RallyStageUtil]::HasIcon($exe)) { Info "$GameExe carries an icon" }
    else { Warn "$GameExe carries no icon (none at src\rally.ico when it was configured): it shows Windows' default icon" }

    # --- nothing is running from this checkout or the output folder ------------
    $running = @(Get-OwnProcesses $GameExe @($Root, $Out))
    if ($running.Count -gt 0) { Fail "$GameExe is running from this checkout or $Out (pid $(($running | ForEach-Object { $_.Id }) -join ', ')): close it first" }

    # --- the SDK the exe was built from ----------------------------------------
    foreach ($f in $BuildFiles) {
        if (-not (Test-Path -LiteralPath (Join-Path $Build $f) -PathType Leaf)) { Fail "no $Build\$f (build every target)" }
    }
    $sdkExe = [regex]::Match($exeText, 'rexglue-v([0-9][0-9.]*(?:-dev\.g[0-9a-f]+)?)')
    if (-not $sdkExe.Success) { Fail "$GameExe carries no SDK stamp (rexglue-v...)" }
    if (Test-Path -LiteralPath (Join-Path $Build 'rexruntime.dll')) {
        Fail "$Build holds rexruntime.dll: that is the DLL form of the build, the bundle is one exe (rebuild in a clean tree)"
    }
    Info "SDK stamp in the exe (the runtime is linked into it): rexglue-v$($sdkExe.Groups[1].Value)"
    $gm = [regex]::Match($sdkExe.Groups[1].Value, '-dev\.g([0-9a-f]+)$')
    if ($gm.Success -and (Get-Command git -ErrorAction SilentlyContinue)) {
        $subHead = (& git -C (Join-Path $Root 'thirdparty\rexglue-sdk') rev-parse HEAD)
        if ($LASTEXITCODE -eq 0 -and $subHead -and -not ([string]$subHead).StartsWith($gm.Groups[1].Value)) {
            Fail "the binaries were built from SDK commit $($gm.Groups[1].Value), the submodule is at ${subHead}: rebuild"
        }
        Info "the submodule is at the commit the binaries were built from ($($gm.Groups[1].Value))"
    }
    # The commit written into the exe by its build (scripts\write_commit.cmake) has to be the one staged.
    $from = [regex]::Match($exeText, 'rally built from commit ([0-9a-f]+|unknown)(\+changed)?\.')
    $wrongBuild = ''
    if (-not $from.Success) { $wrongBuild = "$GameExe does not say which commit it was built from" }
    elseif ($from.Groups[2].Success) { $wrongBuild = "$GameExe was built from a checkout with changes, at $($from.Groups[1].Value)" }
    elseif ($from.Groups[1].Value -ne $Commit) { $wrongBuild = "$GameExe was built from $($from.Groups[1].Value), the checkout is at $Commit" }
    if ($wrongBuild -and $Rehearsal) { Warn $wrongBuild }
    elseif ($wrongBuild) { Fail "${wrongBuild}: build it again (scripts\incbuild.ps1)" }
    else { Info "$GameExe was built from that commit" }

    # The SDK's code generator uses GNU binutils' PowerPC disassembler (thirdparty/disasm/ppc-dis.c), which is under
    # the GPL. It has no place in the game: four instruction names that stand in its table and nowhere else.
    # (The notices script looks for whoever names it in the sources.)
    $gpl = @($GplNames | Where-Object { $exeText.Contains($_) })
    if ($gpl.Count -gt 0) { Fail "$GameExe holds $($gpl -join ', '): that is the SDK's ppc-dis.c, GNU binutils code under the GPL. It must not ship; find out what links it (rally.map)" }
    Info "none of the GPL disassembler's names is in $GameExe"

    # --- the output folder: git-ignored when inside the repo -------------------
    if ((Slash $Out).StartsWith((Slash $Root) + '/', [System.StringComparison]::OrdinalIgnoreCase) -and (Get-Command git -ErrorAction SilentlyContinue)) {
        & git -C $Root check-ignore -q -- (Join-Path $Out 'x.zip')
        if ($LASTEXITCODE -ne 0) { Fail "$Out is not covered by .gitignore: a zip could be committed" }
    }

    # --- the shader compiler: Microsoft's two DLLs and their licence files -----
    Step "DirectX Shader Compiler from $Dxc"
    if (-not (Test-Path -LiteralPath $Dxc -PathType Container)) { Fail "-DxcDir $Dxc is not a folder" }
    $dllDir = $Dxc
    if (-not (Test-Path -LiteralPath (Join-Path $dllDir 'dxcompiler.dll'))) { $dllDir = Join-Path $Dxc 'bin\x64' }
    $dxcFiles = [ordered]@{}
    # The release decides what ships: from $DxcAloneFrom on the compiler signs shaders by itself (src\rl_shader_build.cpp
    # has the same number), and dxil.dll, which comes under Microsoft's own terms, stays out.
    $cp = Join-Path $dllDir 'dxcompiler.dll'
    if (-not (Test-Path -LiteralPath $cp -PathType Leaf)) { Fail "no dxcompiler.dll in $Dxc or $Dxc\bin\x64" }
    $vc = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($cp)
    $relm = [regex]::Match($vc.FileVersion, '^([0-9]+\.[0-9]+\.[0-9]+)')
    if (-not $relm.Success) { Fail "cannot read dxcompiler.dll's version ('$($vc.FileVersion)')" }
    $dxcRelease = $relm.Groups[1].Value
    $dxcAlone = [version]$dxcRelease -ge [version]$DxcAloneFrom
    if ($dxcAlone) {
        $PluginDlls = @($PluginDlls | Where-Object { $_ -ne 'dxil.dll' })
        if (-not $PSBoundParameters.ContainsKey('DxcLicenseFiles')) { $DxcLicenseFiles = @('LICENSE-LLVM.txt') }
        elseif ($DxcLicenseFiles -match 'LICENSE-MS') { Fail "LICENSE-MS.txt is for dxil.dll, which does not ship with DXC $dxcRelease" }
    }
    # dxcompiler.dll is under this one, whatever else is named.
    if ($DxcLicenseFiles -notcontains 'LICENSE-LLVM.txt') { Fail "-DxcLicenseFiles has to name LICENSE-LLVM.txt, the licence of dxcompiler.dll" }
    if (-not $dxcAlone -and $DxcLicenseFiles -notcontains 'LICENSE-MS.txt') { Fail "DXC $dxcRelease needs dxil.dll, and -DxcLicenseFiles has to name LICENSE-MS.txt, its licence" }
    foreach ($d in $PluginDlls) {
        $p = Join-Path $dllDir $d
        if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { Fail "no $d in $Dxc or $Dxc\bin\x64" }
        $sig = Get-AuthenticodeSignature -LiteralPath $p
        if ($sig.Status -ne 'Valid') { Fail "$p is not validly signed (Authenticode: $($sig.Status))" }
        if ($sig.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { Fail "$p is signed by '$($sig.SignerCertificate.Subject)', not Microsoft" }
        $dxcFiles[$d] = $p
    }
    if ($dxcAlone) {
        $dxcNames = 'dxcompiler.dll'
        $dxcVersions = "dxcompiler.dll $($vc.FileVersion)"
        Info "${dxcVersions}: Microsoft-signed, DXC release $dxcRelease. It signs shaders by itself: dxil.dll does not ship"
    } else {
        $vd = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($dxcFiles['dxil.dll'])
        if ($vd.ProductVersion -notmatch [regex]::Escape($dxcRelease)) {
            Fail "dxcompiler.dll is $($vc.FileVersion) but dxil.dll is $($vd.ProductVersion): take both from the same DXC release"
        }
        $dxcNames = 'dxcompiler.dll, dxil.dll'
        $dxcVersions = "dxcompiler.dll $($vc.FileVersion), dxil.dll $($vd.FileVersion)"
        Info "${dxcVersions}: Microsoft-signed, DXC release $dxcRelease"
        Warn "DXC $dxcRelease needs dxil.dll, and that file is under MICROSOFT'S OWN TERMS (LICENSE-MS.txt): among other"
        Warn "things users must agree to terms that protect Microsoft. A release from $DxcAloneFrom on ships without it."
    }
    $licencePaths = @()
    $missingLic = @()
    foreach ($l in $DxcLicenseFiles) {
        $p = Join-Path $Dxc $l
        if (Test-Path -LiteralPath $p -PathType Leaf) { $licencePaths += $p } else { $missingLic += $l }
    }
    if ($missingLic.Count -gt 0) {
        $why = "the licence file(s) $($missingLic -join ', ') of the DirectX Shader Compiler release are not in $Dxc. " +
               "$dxcNames may only ship with them. Unpack Microsoft's DirectXShaderCompiler release " +
               "v$dxcRelease zip (github.com/microsoft/DirectXShaderCompiler/releases) and pass that folder as -DxcDir."
        if (-not $TestWithoutDxcLicences) { Fail $why }
        Warn $why
        Warn 'staging anyway for a TEST (-TestWithoutDxcLicences): the bundle is named NOT-FOR-RELEASE and must not be published'
    } else {
        Info "licence files: $($DxcLicenseFiles -join ', ')"
    }

    # --- notices: the committed file must be what the generator writes now -----
    Step 'THIRD-PARTY-NOTICES.txt is current'
    $bash = $null
    foreach ($c in "$env:ProgramFiles\Git\bin\bash.exe", "${env:ProgramFiles(x86)}\Git\bin\bash.exe") { if (Test-Path -LiteralPath $c) { $bash = $c; break } }
    if (-not $bash) { Fail 'Git Bash (bash.exe) is needed to check THIRD-PARTY-NOTICES.txt against scripts\gen_third_party_notices.sh' }
    New-Item -ItemType Directory -Force -Path $Out | Out-Null
    $genOut = Join-Path $Out '_notices.tmp'
    Push-Location $Root
    try {
        cmd.exe /c "`"$bash`" scripts/gen_third_party_notices.sh > `"$genOut`""
        if ($LASTEXITCODE -ne 0) { Fail 'gen_third_party_notices.sh failed' }
    } finally { Pop-Location }
    # (Line ends aside: git may write either kind into a checkout.)
    $fresh = (Latin1 ([System.IO.File]::ReadAllBytes($genOut))) -replace "`r", ''
    $kept = (Latin1 ([System.IO.File]::ReadAllBytes((Join-Path $Root 'THIRD-PARTY-NOTICES.txt')))) -replace "`r", ''
    if (-not [string]::Equals($fresh, $kept, [System.StringComparison]::Ordinal)) {
        Fail 'THIRD-PARTY-NOTICES.txt is not what scripts\gen_third_party_notices.sh writes now (a submodule pin moved?): regenerate and commit it'
    }
    Remove-Item -LiteralPath $genOut -Force
    Info 'identical to a fresh run of the generator'

    # --- stage into a fresh folder ----------------------------------------------
    Step "stage $Stage"
    $CommitFile = Join-Path $Out "$Name.commit.txt"
    foreach ($p in @($Stage, $Zip, "$Zip.sha256", $CommitFile, $BootDir, $ScratchDir)) {
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
    }
    New-Item -ItemType Directory -Force -Path $Stage | Out-Null

    $expected = New-Object System.Collections.Generic.List[string]    # relative, forward slashes
    foreach ($f in $BuildFiles) {
        Copy-Item -LiteralPath (Join-Path $Build $f) -Destination (Join-Path $Stage $f)
        $expected.Add($f)
    }
    foreach ($d in $dxcFiles.Keys) {
        Copy-Item -LiteralPath $dxcFiles[$d] -Destination (Join-Path $Stage $d)
        $expected.Add($d)
    }

    foreach ($k in $RepoFiles.Keys) {
        Copy-AsCrlf (Join-Path $Root $k) (Join-Path $Stage $RepoFiles[$k])
        $expected.Add($RepoFiles[$k])
    }

    # The notices: the repo's file, then the DXC release's licence texts.
    $nl = "`n"
    $tail = $nl + $nl + ('=' * 79) + $nl + "DIRECTX SHADER COMPILER ($dxcNames, beside rally.exe)" + $nl +
            "${dxcVersions}: Microsoft's DirectXShaderCompiler release $dxcRelease" + $nl +
            'https://github.com/microsoft/DirectXShaderCompiler' + $nl + ('=' * 79) + $nl + $nl +
            'Microsoft''s, unchanged, as its release of the DirectX Shader Compiler ships' + $nl +
            'it. The licence of that release follows, as it is. SPIRV-Tools is inside' + $nl +
            'dxcompiler.dll as well: its licence (Apache-2.0), further up in this file under' + $nl +
            '"SPIRV-Tools", covers that copy too.' + $nl
    if ($licencePaths.Count -eq 0) {
        $tail += $nl + '[THE LICENCE TEXTS ARE MISSING: this is a test bundle, NOT FOR RELEASE.]' + $nl
    }
    foreach ($p in $licencePaths) {
        $text = [System.IO.File]::ReadAllText($p) -replace "`r", ''
        $tail += $nl + ('-' * 79) + $nl + [System.IO.Path]::GetFileName($p) + $nl + ('-' * 79) + $nl + $nl + $text.TrimEnd("`n") + $nl
    }
    $notices = [System.IO.File]::ReadAllBytes((Join-Path $Root 'THIRD-PARTY-NOTICES.txt'))
    $all = New-Object System.IO.MemoryStream
    $all.Write($notices, 0, $notices.Length)
    $tb = (New-Object System.Text.UTF8Encoding $false).GetBytes($tail)
    $all.Write($tb, 0, $tb.Length)
    [System.IO.File]::WriteAllBytes((Join-Path $Stage 'THIRD-PARTY-NOTICES.txt'), [RallyStageUtil]::Crlf($all.ToArray()))
    $expected.Add('THIRD-PARTY-NOTICES.txt')

    if ($TestWithoutDxcLicences) {
        $nf = "NOT FOR RELEASE.`n`nThis bundle was staged for a test without the licence files of the DirectX`n" +
              "Shader Compiler ($dxcNames). Do not publish or share it.`n"
        [System.IO.File]::WriteAllBytes((Join-Path $Stage 'NOT-FOR-RELEASE.txt'), [RallyStageUtil]::Crlf([System.Text.Encoding]::ASCII.GetBytes($nf)))
        $expected.Add('NOT-FOR-RELEASE.txt')
    }

    if ($Placeholder) {
        New-Item -ItemType Directory -Force -Path (Join-Path $Stage 'assets') | Out-Null
        $ph = "Put your $GameName game files here.`n`n" +
              "This folder must hold the extracted contents of your own XBLA content package:`n" +
              "default.xex plus every other file from the package, directly in this folder.`n" +
              "The easiest way is to start $GameExe one level up: its set-up window asks for`n" +
              "the package and unpacks it here. RUN.txt explains the other ways.`n"
        [System.IO.File]::WriteAllBytes((Join-Path $Stage 'assets\PUT_GAME_FILES_HERE.txt'), [RallyStageUtil]::Crlf([System.Text.Encoding]::ASCII.GetBytes($ph)))
        $expected.Add('assets/PUT_GAME_FILES_HERE.txt')
    }

    # --- the staged tree: exactly the allow-list, nothing of the game ----------
    Step 'check the staged tree'
    $stageFull = (Resolve-Path -LiteralPath $Stage).Path
    $files = @(Get-ChildItem -LiteralPath $Stage -Recurse -File)
    $rel = @($files | ForEach-Object { (Slash $_.FullName).Substring((Slash $stageFull).Length + 1) })
    $extra = @($rel | Where-Object { $expected -notcontains $_ })
    $missing = @($expected | Where-Object { $rel -notcontains $_ })
    if ($extra.Count -gt 0) { Fail "not on the allow-list: $($extra -join ', ')" }
    if ($missing.Count -gt 0) { Fail "missing from the stage: $($missing -join ', ')" }
    if ($dxcAlone -and @($rel | Where-Object { $_ -match '(^|/)dxil\.dll$' }).Count -gt 0) { Fail "dxil.dll is in the stage: it does not ship with DXC $dxcRelease" }

    # game data, settings, logs, caches, shaders, debug files: by folder and by name
    $badName = '(^|/)(assets|extracted|generated|dlc|game|gamedata|logs|cache|saves|shader_work|shader_capture|rl_shaders|rl_frames|media|58410AC2|000D0000)(/|$)|' +
               '\.(xex|xexp|xpr|xsb|xwb|xma|wmv|iso|god|stfs|ini|log|bin|stamp|pdb|ilk|exp|lib|obj|map|dmp|dump|bak|trace|hlsl|dxil|spv|cso|ppm|tmp)$|' +
               'rally_shaders|rl_shaders_used|pipeline_list|TracyClient|(^|/)[0-9A-F]{40,42}$'
    foreach ($r in $rel) {
        if ($r -eq 'assets/PUT_GAME_FILES_HERE.txt' -and $Placeholder) { continue }
        if ($r -match $badName) { Fail "game data, a setting file, a log, a cache or a shader file in the stage: $r" }
    }
    # nothing named like a file of the game, when the repo has the unpacked game to compare with
    $gameRoot = Join-Path $Root $DataRoot
    if (Test-Path -LiteralPath (Join-Path $gameRoot 'default.xex')) {
        $gameNames = @{}
        foreach ($g in Get-ChildItem -LiteralPath $gameRoot -Recurse -File) { $gameNames[$g.Name.ToLowerInvariant()] = $true }
        foreach ($f in $files) {
            if ($gameNames.ContainsKey($f.Name.ToLowerInvariant())) { Fail "$($f.Name) is named like a file of the game ($DataRoot\)" }
        }
        Info "no staged file is named like one of the $($gameNames.Count) files of the game"
    }
    foreach ($f in $files) {
        if ($f.Extension -in '.exe', '.dll') { continue }
        $head = New-Object byte[] 4
        $fs = [System.IO.File]::OpenRead($f.FullName)
        try { [void]$fs.Read($head, 0, 4) } finally { $fs.Dispose() }
        $magic = [System.Text.Encoding]::ASCII.GetString($head)
        if ($magic -in 'LIVE', 'PIRS', 'CON ', 'XEX2', 'XEX1') { Fail "$($f.Name) starts with '$magic': it looks like an Xbox 360 package or executable" }
    }
    Info "$($rel.Count) files, all on the allow-list; nothing from assets/, extracted/, generated/; no package, ini, log, cache or shader file"

    # text: CRLF throughout, and no absolute path of any machine
    foreach ($f in $files) {
        if ($f.Extension -in '.exe', '.dll') { continue }
        $b = [System.IO.File]::ReadAllBytes($f.FullName)
        if ([RallyStageUtil]::HasBareLf($b)) { Fail "$($f.Name) has a line end that is not CRLF" }
        $drive = [regex]::Match((Latin1 $b), '(?<![A-Za-z])[A-Za-z]:\\[A-Za-z0-9_]')
        if ($drive.Success) { Fail "$($f.Name) holds a Windows path ('$($drive.Value)...')" }
    }
    Info 'text files are CRLF throughout and hold no Windows path'

    # recomplauncher.json: readable, of this repository, and the programs it starts are in the bundle
    try { $rlj = [System.IO.File]::ReadAllText((Join-Path $Stage 'recomplauncher.json')) | ConvertFrom-Json } catch { Fail "recomplauncher.json is not JSON: $($_.Exception.Message)" }
    if ($rlj.repo -ne "springah/${GameId}_recomp") { Fail "recomplauncher.json names the repository '$($rlj.repo)'" }
    foreach ($p in @($rlj.start.program) + @($rlj.prepare.program)) {
        if ($rel -notcontains $p) { Fail "recomplauncher.json starts '$p', which is not in the stage" }
    }
    Info "recomplauncher.json: starts and sets up with $(@($rlj.start.program) -join ', ')"

    # no path of the build machine in anything that ships
    $rootRx = New-Object System.Text.RegularExpressions.Regex(([regex]::Escape((Slash $Root)) -replace '/', '[\\/]+'), 'IgnoreCase')
    foreach ($f in $files) {
        $b = [System.IO.File]::ReadAllBytes($f.FullName)
        $hit = Find-Rx $UserPathRx $b
        if ($hit) { Fail "a user folder of this machine is recorded in $($f.Name): '$hit'" }
        if ($UserNameRx) {
            $hit = Find-Rx $UserNameRx $b
            if ($hit) { Fail "this machine's user name is recorded as a folder in $($f.Name): '$hit'" }
        }
        if (($BuildFiles -contains $f.Name) -and -not $AllowBuildPaths) {
            $hit = Find-Rx $rootRx $b
            if ($hit) {
                Fail ("the build folder is recorded in $($f.Name) ('$hit'): this build has no -ffile-prefix-map (see CMakeLists.txt). " +
                      'Fix the build, or pass -AllowBuildPaths to stage it anyway')
            }
        }
    }
    $pathNote = if ($AllowBuildPaths) { ' (build-folder paths allowed by -AllowBuildPaths)' } else { ', no build-folder path in the binaries' }
    Info ('no user folder or user name in any staged file' + $pathNote)

    # DLLs: every one is imported by something staged (or is loaded by name),
    # and everything the staged binaries import is staged or part of Windows
    $stagedBins = @($files | Where-Object { $_.Extension -in '.exe', '.dll' })
    $stagedNames = @($stagedBins | ForEach-Object { $_.Name.ToLowerInvariant() })
    $importedBy = @{}
    foreach ($f in $stagedBins) {
        foreach ($imp in [RallyStageUtil]::Imports($f.FullName)) {
            $n = $imp.ToLowerInvariant()
            if (-not $importedBy.ContainsKey($n)) { $importedBy[$n] = @() }
            $importedBy[$n] += $f.Name
            if ($stagedNames -contains $n) { continue }
            if ($n -like 'api-ms-win-*' -or $n -like 'ext-ms-win-*') { continue }
            if (Test-Path -LiteralPath (Join-Path $env:WINDIR "System32\$imp")) { continue }
            Fail "$($f.Name) imports $imp, which is neither staged nor part of Windows"
        }
    }
    foreach ($f in @($stagedBins | Where-Object { $_.Extension -eq '.dll' })) {
        if (-not $importedBy.ContainsKey($f.Name.ToLowerInvariant()) -and $PluginDlls -notcontains $f.Name) {
            Fail "$($f.Name) is staged but nothing staged imports it and it is not loaded by name"
        }
    }
    Info ('DLLs: ' + (@($stagedBins | Where-Object { $_.Extension -eq '.dll' } | ForEach-Object { $_.Name }) -join ', ') +
          '; loaded by name rather than imported: ' + ($PluginDlls -join ', ') + '; every import is staged or part of Windows')

    # --- zip + sha256 -----------------------------------------------------------
    Step "zip $Zip"
    $order = @($rel | Sort-Object { ($_ -split '/').Count }, { $_ })
    $fs = [System.IO.File]::Open($Zip, [System.IO.FileMode]::CreateNew)
    try {
        $za = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create)
        try {
            [void]$za.CreateEntry("$Name/")
            $dirs = @($rel | Where-Object { $_.Contains('/') } | ForEach-Object { $_.Substring(0, $_.LastIndexOf('/')) } | Sort-Object -Unique)
            foreach ($d in $dirs) { [void]$za.CreateEntry("$Name/$d/") }
            foreach ($r in $order) {
                $e = $za.CreateEntry("$Name/$r", [System.IO.Compression.CompressionLevel]::Optimal)
                $es = $e.Open()
                try {
                    $src = [System.IO.File]::OpenRead((Join-Path $Stage ($r -replace '/', '\')))
                    try { $src.CopyTo($es) } finally { $src.Dispose() }
                } finally { $es.Dispose() }
            }
        } finally { $za.Dispose() }
    } finally { $fs.Dispose() }
    $hash = (Get-FileHash -Algorithm SHA256 $Zip).Hash.ToLowerInvariant()
    [System.IO.File]::WriteAllBytes("$Zip.sha256", [System.Text.Encoding]::ASCII.GetBytes("$hash  $Name.zip`n"))
    Info "sha256 $hash"

    # what was zipped is what was staged: one root folder, forward slashes, same bytes
    $z = [System.IO.Compression.ZipFile]::OpenRead($Zip)
    try {
        foreach ($e in $z.Entries) {
            if ($e.FullName.Contains('\')) { Fail "zip entry with a backslash: $($e.FullName)" }
            if (-not $e.FullName.StartsWith("$Name/")) { Fail "zip entry outside the root folder: $($e.FullName)" }
        }
        $zf = @($z.Entries | Where-Object { -not $_.FullName.EndsWith('/') })
        if ($zf.Count -ne $rel.Count) { Fail "the zip holds $($zf.Count) files, the stage $($rel.Count)" }
        foreach ($e in $zf) {
            $r = $e.FullName.Substring($Name.Length + 1)
            if ($expected -notcontains $r) { Fail "zip entry not on the allow-list: $($e.FullName)" }
            $s = $e.Open()
            try {
                $sha = [System.Security.Cryptography.SHA256]::Create()
                $zh = [System.BitConverter]::ToString($sha.ComputeHash($s)).Replace('-', '')
            } finally { $s.Dispose() }
            if ($zh -ne (Get-FileHash -Algorithm SHA256 (Join-Path $Stage ($r -replace '/', '\'))).Hash) { Fail "zip entry differs from the staged file: $r" }
        }
        Info "re-read: $($zf.Count) files, one root folder, no backslashes, bytes identical to the stage"
    } finally { $z.Dispose() }

    # --- boot check, as a player has it minus game data -------------------------
    if ($SkipBoot) {
        Step 'boot check SKIPPED (-SkipBoot)'
    } else {
        Step "boot check ($BootSeconds s) on the unzipped zip"
        if (-not $BootGameData) { $BootGameData = Join-Path $Root $DataRoot }
        $BootGameData = Resolve-Under $BootGameData
        if (-not (Test-Path -LiteralPath (Join-Path $BootGameData 'default.xex'))) {
            Fail "no default.xex in $BootGameData for the boot check (pass -BootGameData <folder>, or -SkipBoot)"
        }
        New-Item -ItemType Directory -Force -Path $BootDir, $ScratchDir | Out-Null
        [System.IO.Compression.ZipFile]::ExtractToDirectory($Zip, $BootDir)
        $bootRoot = Join-Path $BootDir $Name
        # The game data is read where it is; the saves go to a scratch folder; rally.ini,
        # cache\ (the shaders it builds) and logs\ are made beside the unzipped exe and go
        # with the boot folder.
        # Nobody may be watching: no sound, and no message box that stays on the screen.
        $savedQuiet = $env:RL_NOAUDIO
        $savedBoxes = $env:RECOMP_NO_BOXES
        # Only Windows on the PATH, as on a player's PC: the Windows SDK has a dxil.dll of its own.
        $savedPath = $env:Path
        try {
            $env:RL_NOAUDIO = '1'
            $env:RECOMP_NO_BOXES = '1'
            $env:Path = "$env:SystemRoot\System32;$env:SystemRoot"
            $proc = Start-Process -FilePath (Join-Path $bootRoot $GameExe) -WorkingDirectory $bootRoot -PassThru `
                -ArgumentList "--game_data_root=`"$BootGameData`"", "--user_data_root=`"$ScratchDir`""
        } finally { $env:RL_NOAUDIO = $savedQuiet; $env:RECOMP_NO_BOXES = $savedBoxes; $env:Path = $savedPath }
        $alive = $false; $resp = $false; $title = ''
        try {
            for ($i = 0; $i -lt $BootSeconds; $i++) {
                Start-Sleep -Seconds 1
                if ($proc.HasExited) { break }
            }
            $proc.Refresh()
            $alive = -not $proc.HasExited
            if ($alive) { $resp = $proc.Responding; $title = $proc.MainWindowTitle }
        } finally {
            if (-not $proc.HasExited) {
                [void]$proc.CloseMainWindow()
                if (-not $proc.WaitForExit(20000)) { $proc.Kill(); [void]$proc.WaitForExit(10000) }
            }
        }
        $exitCode = $proc.ExitCode
        $logs = @(Get-ChildItem -LiteralPath (Join-Path $bootRoot 'logs') -Filter "$LogPrefix*.log" -ErrorAction SilentlyContinue)
        $lines = @($logs | ForEach-Object { Get-Content -LiteralPath $_.FullName })
        $allErr = @($lines | Where-Object { $_ -match '\[(error|critical)\]' })
        $errLines = @($allErr | Where-Object { $l = $_; -not @($KnownLogErrors | Where-Object { $l -match $_ }).Count })
        $knownCount = $allErr.Count - $errLines.Count
        $nWarn = @($lines | Where-Object { $_ -match '\[warning\]' }).Count
        $shaderFile = Test-Path -LiteralPath (Join-Path $bootRoot 'cache\rally_shaders.bin')
        Info "alive after $BootSeconds s: $alive; responding: $resp; window title: '$title'; exit code on close: $exitCode"
        Info "$($logs.Count) log file(s), $($lines.Count) lines: [error]/[critical] = $($errLines.Count) (+ $knownCount known and allowed), [warning] = $nWarn; cache\rally_shaders.bin written: $shaderFile"
        if (-not $alive) { Fail "the staged exe was not running after $BootSeconds s (exit code $exitCode); see $bootRoot\logs" }
        if (-not $resp) { Fail 'the staged exe did not respond' }
        if (-not $title.StartsWith("$TitleStamp$TreeVer")) { Fail "the window title is '$title', expected it to start with '$TitleStamp$TreeVer'" }
        if ($logs.Count -eq 0) { Fail 'the staged exe wrote no log' }
        if ($errLines.Count -gt 0) { Fail "$($errLines.Count) [error]/[critical] line(s) in the boot log, the first: $($errLines[0]) (compare with the same run from the build tree; the log is in $bootRoot\logs)" }
        # How the shaders were signed, in the exe's own words.
        $signed = [string]@($lines | Where-Object { $_ -match 'dxcompiler\.dll .* signs? shaders' } | ForEach-Object { $_ -replace '^.*?rl_plume: ', '' })[0]
        if ($signed) { Info $signed }
        if ($dxcAlone -and ($signed -notmatch 'by itself' -or $signed -match 'is loaded|does not sign')) {
            Fail "with DXC $dxcRelease the exe should sign shaders with no dxil.dll; its log says: '$signed'"
        }
        if (-not $shaderFile) { Fail "the staged exe built no shader file (cache\rally_shaders.bin): the shader compiler did not work from the bundle" }
        Remove-Item -LiteralPath $BootDir, $ScratchDir -Recurse -Force
    }

    # --- done -------------------------------------------------------------------
    # Once more: the zip took a minute to make.
    if ((Get-Checkout) -ne $Commit) { Fail 'the checkout moved to another commit meanwhile: stage again' }
    [System.IO.File]::WriteAllBytes($CommitFile, [System.Text.Encoding]::ASCII.GetBytes("$Commit`r`n"))
    Step 'done'
    $zi = Get-Item -LiteralPath $Zip
    Write-Host ''
    Write-Host 'zip contents:'
    foreach ($r in $order) {
        Write-Host ('  {0,12:N0}  {1}/{2}' -f (Get-Item -LiteralPath (Join-Path $Stage ($r -replace '/', '\'))).Length, $Name, $r)
    }
    Write-Host ('  zip: {0:N0} bytes ({1:N1} MiB)  {2}' -f $zi.Length, ($zi.Length / 1MB), $Zip)
    Write-Host "  sha256: $hash"
    Write-Host "  commit: $Commit  $CommitFile"
    if ($Rehearsal) { Write-Host '  A REHEARSAL: never upload it.' -ForegroundColor Yellow }
    if ($TestWithoutDxcLicences) { Write-Host '  NOT FOR RELEASE: staged without the DXC licence files.' -ForegroundColor Yellow }
    Write-Host ('  {0:N0} s' -f ((Get-Date) - $startedAt).TotalSeconds)
} catch {
    # The boot folder stays for its log (the next run removes it); the scratch saves go.
    if ($ScratchDir -and (Test-Path -LiteralPath $ScratchDir)) { Remove-Item -LiteralPath $ScratchDir -Recurse -Force -ErrorAction SilentlyContinue }
    $msg = $_.Exception.Message
    if ($msg -notlike 'REFUSED:*') { $msg = "FAILED: $msg (line $($_.InvocationInfo.ScriptLineNumber))" }
    Write-Host $msg -ForegroundColor Red
    exit 1
}
