<#
=============================================================================
 Acme Arsenal (575207D2) recompilation pipeline, Windows, clang-cl + Ninja.
 Needs your own copy of the Xbox 360 game (disc image or extracted disc).
 The Windows counterpart of build.sh; same steps, same folders.

   0. install the game (-Game)           -> game\   (title ID checked)
   1. clone XenonRecomp (pinned)         -> tools\XenonRecomp
   2. build XenonAnalyse, XenonRecomp, find_helpers, acme_install
   3. check the helper addresses in config\575207D2.toml
   4. XenonAnalyse: jump tables           -> config\575207D2_switch_tables.toml
   5. XenonRecomp: C++ codegen            -> ppc\
   6. re-configure + build the game       -> bin\AcmeArsenalRecomp.exe
   7. (-Package) zip                      -> dist\AcmeArsenalRecomp-windows-x86_64.zip

 Needs: Visual Studio 2022 (or Build Tools) with "Desktop development with
 C++" and "C++ Clang tools for Windows" (clang-cl 18 or later; or LLVM 18+
 from llvm.org), Git, CMake 3.20+, Ninja (all included with Visual Studio).
 Run from any PowerShell window: the Visual Studio environment is loaded
 automatically.

   .\build.ps1 -Game D:\acme-arsenal.iso -FindHelpers -Autofill
   .\build.ps1
   .\build.ps1 -Package

 Options:
   -Game PATH      install the game from your .iso or extracted folder first
   -FindHelpers    print helper addresses found in game\default.xex and stop
   -Autofill       with -FindHelpers: write them into the TOML (zeros only)
   -Reanalyse      regenerate the switch-table TOML (the old one is backed up)
   -ToolsOnly      stop after step 2
   -CodegenOnly    stop after step 5
   -SkipCodegen    skip steps 3-5 (rebuild the runtime against existing ppc\)
   -Release        Release build (default RelWithDebInfo)
   -Clean          delete build\ and ppc\*.cpp|h before starting
   -Package        after building, make the downloadable zip
   -Jobs N         parallel jobs (default: number of processors)
=============================================================================
#>
[CmdletBinding()]
param(
    [string]$Game,
    [switch]$FindHelpers,
    [switch]$Autofill,
    [switch]$Reanalyse,
    [switch]$ToolsOnly,
    [switch]$CodegenOnly,
    [switch]$SkipCodegen,
    [switch]$Release,
    [switch]$Clean,
    [switch]$Package,
    [int]$Jobs = [Environment]::ProcessorCount
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$Root = $PSScriptRoot
Set-Location $Root

$XenonRecompUrl = 'https://github.com/hedge-dev/XenonRecomp'
$XenonRecompRev = 'ddd128bcca99fe8bfbb99bea583c972351fa6ace'   # tested revision (2025-08-04)

$Toml = 'config\575207D2.toml'
$SwitchToml = 'config\575207D2_switch_tables.toml'
$Xex = 'game\default.xex'
$BuildDir = 'build'
$BuildType = if ($Release) { 'Release' } else { 'RelWithDebInfo' }

function Log([string]$m)  { Write-Host "==> $m" -ForegroundColor Cyan }
function Warn([string]$m) { Write-Host "warning: $m" -ForegroundColor Yellow }
function Die([string]$m)  { Write-Host "error: $m" -ForegroundColor Red; exit 1 }
function Run([string]$exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { Die "$exe failed (exit code $LASTEXITCODE)" }
}

# ---- 0. Visual Studio environment ------------------------------------------------
function Import-VsEnvironment {
    if ($env:VSCMD_VER -and (Get-Command clang-cl -ErrorAction SilentlyContinue)) { return }
    if (-not ${env:ProgramFiles(x86)}) { Die 'build.ps1 is for Windows. On Linux use ./build.sh (add --windows to cross-compile).' }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        Die 'Visual Studio 2022 not found. Install it (or the Build Tools) with "Desktop development with C++" and "C++ Clang tools for Windows".'
    }
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { Die 'Visual Studio has no C++ tools. Add "Desktop development with C++" in the Visual Studio Installer.' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    Log "loading the Visual Studio environment ($vs)"
    cmd /c "`"$vcvars`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }
    # Visual Studio's bundled LLVM (C++ Clang tools), if clang-cl is not on PATH yet.
    if (-not (Get-Command clang-cl -ErrorAction SilentlyContinue)) {
        $llvm = Join-Path $vs 'VC\Tools\Llvm\x64\bin'
        if (Test-Path $llvm) { $env:PATH = "$llvm;$env:PATH" }
    }
}
Import-VsEnvironment

foreach ($tool in 'git', 'cmake', 'ninja', 'clang-cl') {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        Die "'$tool' not found. Install Git, and in the Visual Studio Installer add CMake tools and 'C++ Clang tools for Windows' (or LLVM 18+ from llvm.org)."
    }
}
$clangVersion = (& clang-cl --version | Select-Object -First 1)
if ($clangVersion -match 'version (\d+)') {
    if ([int]$Matches[1] -lt 18) { Die "$clangVersion found; XenonRecomp needs clang 18 or later (update Visual Studio, or install LLVM from llvm.org)" }
}

if ($Clean) {
    Log 'cleaning build\ and ppc\'
    if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir }
    Get-ChildItem ppc -File -Include *.cpp, *.h -Recurse -ErrorAction SilentlyContinue | Remove-Item -Force
}

# ---- 1. XenonRecomp --------------------------------------------------------------
if (-not (Test-Path 'tools\XenonRecomp\CMakeLists.txt')) {
    Log "cloning XenonRecomp @ $($XenonRecompRev.Substring(0, 7))"
    Run git @('clone', $XenonRecompUrl, 'tools\XenonRecomp')
    Run git @('-C', 'tools\XenonRecomp', 'checkout', '--quiet', $XenonRecompRev)
    Run git @('-C', 'tools\XenonRecomp', 'submodule', 'update', '--init', '--recursive')
}
$haveRev = (& git -C tools\XenonRecomp rev-parse HEAD).Trim()
if ($haveRev -ne $XenonRecompRev) { Warn "tools\XenonRecomp is at $($haveRev.Substring(0,7)), not the tested $($XenonRecompRev.Substring(0,7))" }

function Configure {
    Run cmake @('-S', '.', '-B', $BuildDir, '-G', 'Ninja',
        '-DCMAKE_C_COMPILER=clang-cl', '-DCMAKE_CXX_COMPILER=clang-cl',
        "-DCMAKE_BUILD_TYPE=$BuildType")
}

# ---- 2. tools --------------------------------------------------------------------
Log "configuring ($BuildType)"
Configure | Out-Null
Log 'building XenonAnalyse, XenonRecomp, find_helpers, acme_install'
Run cmake @('--build', $BuildDir, '-j', "$Jobs", '--target', 'XenonAnalyse', 'XenonRecomp', 'find_helpers', 'acme_install')

$XenonAnalyse = "$BuildDir\XenonRecomp\XenonAnalyse\XenonAnalyse.exe"
$XenonRecomp = "$BuildDir\XenonRecomp\XenonRecomp\XenonRecomp.exe"
$FindHelpersExe = "$BuildDir\find_helpers.exe"
$Installer = 'bin\acme_install.exe'
$PpcContextH = 'tools\XenonRecomp\XenonUtils\ppc_context.h'

if ($ToolsOnly) { Log 'tools built'; exit 0 }

# ---- game files (your own copy; nothing is downloaded) -----------------------------
if ($Game) {
    Log "installing the game from $Game"
    $installArgs = @((Resolve-Path $Game).Path, '--dest', 'game')
    if (Test-Path $Xex) { $installArgs += '--force' }
    Run $Installer $installArgs
}
if (-not (Test-Path $Xex)) {
    Die "the game is not installed. This project needs your own copy of Looney Tunes: Acme Arsenal (Xbox 360):
       .\build.ps1 -Game D:\path\to\acme-arsenal.iso     (disc image)
       .\build.ps1 -Game D:\path\to\extracted-disc\      (folder with default.xex)"
}
& $Installer game --verify-only | Out-Null
if ($LASTEXITCODE -ne 0) { Die "$Xex is not Looney Tunes: Acme Arsenal (575207D2); see the message above" }
$hash = (Get-FileHash $Xex -Algorithm SHA256).Hash.ToLower()
Log "input: $Xex  sha256 $($hash.Substring(0, 16))..."

$AnalyseXex = $Xex
$tomlText = Get-Content $Toml -Raw
if ($tomlText -match '(?m)^\s*patched_file_path\s*=\s*"([^"]+)"') {
    $patched = Join-Path 'config' $Matches[1]
    if (Test-Path $patched) { $AnalyseXex = $patched } else { Warn "TU configured but $patched does not exist yet (XenonRecomp creates it)" }
}

$HelperKeys = 'restgprlr_14_address', 'savegprlr_14_address', 'restfpr_14_address', 'savefpr_14_address',
              'restvmx_14_address', 'savevmx_14_address', 'restvmx_64_address', 'savevmx_64_address'

# ---- 3. helper addresses -----------------------------------------------------------
if ($FindHelpers) {
    Log "scanning $AnalyseXex for register save/restore helpers"
    $found = & $FindHelpersExe $AnalyseXex
    $fhStatus = $LASTEXITCODE
    $found | ForEach-Object { Write-Host $_ }
    if ($Autofill) {
        $text = Get-Content $Toml -Raw
        foreach ($line in $found) {
            if ($line -notmatch '^([a-z0-9_]+) = (0x[0-9A-F]+)$') { continue }
            $key = $Matches[1]; $addr = $Matches[2]
            $pattern = "(?m)^($key\s*=\s*)0x0+(?=\s|$)"
            if ($text -match $pattern) {
                $text = [regex]::Replace($text, $pattern, "`${1}$addr")
                Log "  wrote $key = $addr"
            } else {
                Log "  kept existing $key (not zero)"
            }
        }
        [IO.File]::WriteAllText((Join-Path $Root $Toml), $text)
    }
    exit $fhStatus
}

if (-not $SkipCodegen) {
    $text = Get-Content $Toml -Raw
    $missing = @($HelperKeys | Where-Object {
        ($text -match "(?m)^$_\s*=\s*0x0+(\s|$)") -or -not ($text -match "(?m)^$_\s*=")
    })
    if ($missing.Count -gt 0) {
        Warn "these helper addresses in $Toml are still zero: $($missing -join ' ')"
        Write-Host '    Run: .\build.ps1 -FindHelpers -Autofill   (or see docs\CHECKLIST.md section 1)'
        Die 'refusing to run XenonRecomp with missing helpers (the output would be silently wrong)'
    }

    # ---- 4. jump tables ------------------------------------------------------------
    if (-not (Test-Path $SwitchToml) -or $Reanalyse) {
        if (Test-Path $SwitchToml) {
            $backup = "$SwitchToml.$(Get-Date -Format yyyyMMdd-HHmmss).bak"
            Copy-Item $SwitchToml $backup
            Log "backed up old switch tables to $backup"
        }
        Log 'XenonAnalyse: detecting jump tables'
        Run $XenonAnalyse @($AnalyseXex, $SwitchToml)
        $count = (Select-String -Path $SwitchToml -Pattern '^\[\[switch\]\]' -AllMatches).Count
        Log "  $count jump tables -> $SwitchToml"
    } else {
        Log "keeping existing $SwitchToml (use -Reanalyse to regenerate)"
    }

    # ---- 5. codegen ------------------------------------------------------------------
    New-Item -ItemType Directory -Force ppc | Out-Null
    Log 'XenonRecomp: generating C++ into ppc\ (this takes a while and several GB of RAM)'
    & $XenonRecomp $Toml $PpcContextH 2>&1 | Tee-Object -FilePath "$BuildDir\xenonrecomp.log"
    if (-not (Test-Path 'ppc\ppc_config.h')) { Die "XenonRecomp produced no output; see $BuildDir\xenonrecomp.log" }
    $units = (Get-ChildItem 'ppc\ppc_recomp.*.cpp').Count
    Log "  $units translation units; warnings saved in $BuildDir\xenonrecomp.log"
}

if ($CodegenOnly) { Log 'codegen done'; exit 0 }

# ---- 6. game -----------------------------------------------------------------------
if (-not (Test-Path 'ppc\ppc_config.h')) { Die 'ppc\ is empty; run without -SkipCodegen first' }
Log 're-configuring with the generated sources'
Configure | Out-Null
Log "building AcmeArsenalRecomp.exe (-j $Jobs)"
Run cmake @('--build', $BuildDir, '-j', "$Jobs", '--target', 'AcmeArsenalRecomp')
Log "done: bin\AcmeArsenalRecomp.exe   (run from $Root; sandbox mode: --sandbox)"

# ---- 7. package ----------------------------------------------------------------------
if ($Package) {
    $name = 'AcmeArsenalRecomp'
    $stage = "dist\windows\$name"
    $zip = "dist\$name-windows-x86_64.zip"
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Run cmake @('--install', $BuildDir, '--prefix', $stage)
    # Remember which default.xex the executable was recompiled from.
    Set-Content -Path "$stage\config\recompiled_from.sha256" -Value $hash -NoNewline
    if ((Get-ChildItem "$stage\game", "$stage\userdata" -Force -ErrorAction SilentlyContinue).Count -gt 0) {
        Die 'game\ or userdata\ in the package is not empty; refusing to package game data'
    }
    Compress-Archive -Path $stage -DestinationPath $zip
    Log "$zip ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
    Write-Host '    Unzip, then drag your .iso onto install-game.bat, and run play.bat.'
    Write-Host '    The executable contains recompiled game code: share it only with people who own the game.'
}
