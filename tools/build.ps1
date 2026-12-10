# Configure and build from any shell: imports the MSVC environment (headers, libraries,
# linker) and compiles with clang-cl.
#   powershell -ExecutionPolicy Bypass -File tools\build.ps1 [-Disc <game.rvz|.iso>] [-Configure] [-Target red_two]
# -Disc: the user's disc image (or main.dol) to recompile; CMake remembers it (R2_DOL).
# -BuildDir: another build tree (default build\windows, the one the player runs); -VsPath: the
# Visual Studio installation to use (default: the newest); -CMakeArgs:
# extra -D options when that tree is configured.
param(
    [string]$Disc = "",
    [switch]$Configure,
    [string]$Target = "",
    [string]$Config = "RelWithDebInfo",
    [string]$ClangCl = "",
    [string]$BuildDir = "",
    [string[]]$CMakeArgs = @(),
    [string]$VsPath = ""
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$build = if ($BuildDir) { $BuildDir } else { Join-Path $root "build\windows" }

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
# -VsPath: which Visual Studio installation to use (default: the newest with the C++ tools).
# With several installed, the newest one's C++ library may require a newer clang-cl than any
# installed; pass the installation whose own "C++ Clang tools" match, e.g. Build Tools 2022.
if (-not $VsPath) {
    $VsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (-not $vsPath) { throw "Visual Studio C++ build tools not found" }
cmd /c "`"$vsPath\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

if (-not $ClangCl) {
    foreach ($c in @("$vsPath\VC\Tools\Llvm\x64\bin\clang-cl.exe", "$env:ProgramFiles\LLVM\bin\clang-cl.exe", "C:\msys64\ucrt64\bin\clang-cl.exe", "C:\msys64\clang64\bin\clang-cl.exe")) {
        if (Test-Path $c) { $ClangCl = $c; break }
    }
}
if (-not $ClangCl) { throw "clang-cl not found (install LLVM or pass -ClangCl)" }
$lld = Join-Path (Split-Path $ClangCl) "lld-link.exe"
if (Test-Path "$env:ProgramFiles\CMake\bin") { $env:PATH = "$env:ProgramFiles\CMake\bin;$env:PATH" }
$ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
if (-not $ninja -and (Test-Path "C:\msys64\ucrt64\bin\ninja.exe")) { $ninja = "C:\msys64\ucrt64\bin\ninja.exe" }
if (-not $ninja) { throw "ninja not found" }

# Our fixes to Aurora (patches/aurora/*.patch) on top of the upstream submodule: on a clean
# checkout all of them are applied; otherwise each one that is not applied yet (a patch that
# reverse-applies cleanly is already in). Later patches can change the context of earlier ones,
# so on a modified tree a patch that neither reverses nor applies is reported, not fatal.
$auroraClean = -not (git -C "$root\extern\aurora" status --porcelain --untracked-files=no)
foreach ($patch in Get-ChildItem "$root\patches\aurora\*.patch" -ErrorAction SilentlyContinue | Sort-Object Name) {
    if (-not $auroraClean) {
        cmd /c "git -C `"$root\extern\aurora`" apply --ignore-whitespace --reverse --check `"$($patch.FullName)`" 2>nul"
        if ($LASTEXITCODE -eq 0) { continue }
    }
    cmd /c "git -C `"$root\extern\aurora`" apply --ignore-whitespace `"$($patch.FullName)`" 2>nul"
    if ($LASTEXITCODE -eq 0) { Write-Host "applied $($patch.Name)"; continue }
    if ($auroraClean) { throw "could not apply $($patch.Name) to extern/aurora" }
    Write-Host "note: $($patch.Name) neither applies nor reverses on the modified extern/aurora (assumed applied)"
}

if ($Disc) {
    $Disc = (Resolve-Path $Disc).Path
    $Configure = $true
}
if ($Configure -or -not (Test-Path "$build\build.ninja")) {
    # MSYS2/MinGW libraries (fmt, zstd, ...) are not usable from an MSVC-ABI build: keep CMake
    # from finding them through PATH or pkg-config so Aurora fetches its own.
    $ignore = "C:/msys64/ucrt64;C:/msys64/mingw64;C:/msys64/clang64;C:/msys64/usr"
    $args = @("-S", $root, "-B", $build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=$Config",
        "-DCMAKE_C_COMPILER=$ClangCl", "-DCMAKE_CXX_COMPILER=$ClangCl", "-DCMAKE_MAKE_PROGRAM=$ninja",
        "-DCMAKE_IGNORE_PREFIX_PATH=$ignore", "-DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON",
        # (CMake 3.30, as Build Tools 2022 ships it: FindSQLite3 calls pkg_check_modules even with
        # PkgConfig disabled and fails; Aurora fetches its own SQLite instead)
        "-DCMAKE_DISABLE_FIND_PACKAGE_SQLite3=ON")
    if (Test-Path $lld) { $args += "-DCMAKE_LINKER=$lld" }
    $args += "-DR2_FLAT_CALLS=ON"  # (said outright: a build folder from before 0.3.2 has it OFF in its cache)
    if ($Disc) { $args += "-DR2_DOL=$Disc" }
    # -CMakeArgs "-DA=1 -DB=2" arrives as one string when run with powershell -File: split it
    # before each -D (a value may still contain spaces: -DR2_EXTRA_CODE=C:\My Games\rescode)
    foreach ($a in $CMakeArgs) { $args += ($a.Trim() -split '\s+(?=-D)') }
    cmake @args
    if ($LASTEXITCODE) { throw "configure failed" }
}
if ($Target) { cmake --build $build --target $Target } else { cmake --build $build }
if ($LASTEXITCODE) { throw "build failed" }
