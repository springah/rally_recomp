<#
.SYNOPSIS
    Incremental rebuild of rally.exe after a change to the hand-written sources.

.DESCRIPTION
    build.ps1 without its slow, already-done parts: no tool check, no SDK CLI
    build, no extraction and no code generation (regen.sh rewrites every
    generated file, and the whole game then compiles again). It enters the
    Visual Studio x64 developer environment and runs the preset's build, so
    only what changed is compiled, and rally.exe is linked.

    build.ps1 must have run once for the same configuration.

.EXAMPLE
    .\scripts\incbuild.ps1
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'RelWithDebInfo', 'Debug')]
    [string]$Config = 'Release'
)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$preset = "win-amd64-$($Config.ToLower())"
$buildDir = Join-Path $Root "out\build\$preset"
if (-not (Test-Path (Join-Path $buildDir 'build.ninja'))) {
    throw "$buildDir is not configured yet: run build.ps1 once first."
}

# A configure that failed half-way can leave CMake's options for this configuration
# empty; everything built after that is unoptimised, with every assertion on.
$cache = [System.IO.File]::ReadAllText((Join-Path $buildDir 'CMakeCache.txt'))
foreach ($o in "CMAKE_C_FLAGS_$($Config.ToUpper())", "CMAKE_CXX_FLAGS_$($Config.ToUpper())") {
    if ($cache -notmatch "(?m)^${o}:[A-Z]+=[^\r\n]*\S") {
        throw "$buildDir has an empty ${o}: a configure failed there. Delete that folder and run build.ps1."
    }
}

# The presets name bare clang / clang++, and a change to CMakeLists.txt configures
# again: without LLVM on PATH that fails, and empties the options above. The same
# LLVM as build.ps1: the standalone install first, then PATH.
$clang = Join-Path $env:ProgramFiles 'LLVM\bin\clang++.exe'
if (-not (Test-Path $clang)) {
    $found = Get-Command clang++.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $found) { throw 'clang++.exe was not found under C:\Program Files\LLVM\bin or on PATH: install LLVM (build.ps1 does). Nothing was built.' }
    $clang = $found.Source
}
$llvmBin = Split-Path $clang -Parent

# A Unix tool set that is first on PATH (devkitPro's msys2, Cygwin) shadows
# cmake and link; move such folders to the end, as build.ps1 does.
$parts = @($env:Path -split ';' | Where-Object { $_ })
$unix = @($parts | Where-Object {
    $_ -match '(?i)\\(msys2|msys64|msys32|cygwin|cygwin64)\\usr\\bin\\?$' -or $_ -match '(?i)\\devkitPro\\'
})
if ($unix.Count -gt 0) { $env:Path = (@($parts | Where-Object { $unix -notcontains $_ }) + $unix) -join ';' }

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw 'vswhere.exe not found: Visual Studio Build Tools are not installed.' }
# -requires: the newest Visual Studio on a machine may have no C++ tools.
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw 'No Visual Studio installation with the C++ tools was found.' }
$env:Path = "$(Split-Path $vswhere -Parent);$env:Path"
Import-Module (Join-Path $vsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64 -no_logo' | Out-Null
$env:Path = "$llvmBin;$env:Path"    # ahead of any clang Visual Studio brings

Push-Location $Root
try {
    & cmake --build --preset $preset
    if ($LASTEXITCODE -ne 0) { throw "cmake --build exited with code $LASTEXITCODE." }
} finally {
    Pop-Location
}
Get-Item (Join-Path $buildDir 'rally.exe') | Select-Object FullName, Length, LastWriteTime | Format-List
