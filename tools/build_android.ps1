# Builds Red Three for Android and packs a signed APK, without Gradle: the NDK's CMake toolchain
# compiles libmain.so (the program with SDL and Dawn linked in), the SDK's build tools do the
# rest (javac + d8 for SDL's, Aurora's and the app's Java classes, aapt2 for the manifest and
# icons, zipalign, apksigner). * Red Two's Android port (shelved there), with Red Three's
# release, app ID and ABI options.
#   powershell -ExecutionPolicy Bypass -File tools\build_android.ps1 -Disc <rvz|iso> -ExtraCode <rescode folder>
#       [-Game GLRE64] [-Abi arm64-v8a|x86_64] [-AppId <id>] [-CMakeArgs "-DA=1 -DB=2"] [-HostRecomp <r2recomp.exe>]
#       [-VersionName 0.3.2] [-VersionCode 30200] [-Out <apk>] [-Keystore <jks>] [-Configure]
#       [-PgoGen | -PgoUse <file.profdata>|auto]
# -Game: the release (disc ID) to build, as R2_GAME: GLRE64 (USA), GLRP64, GLRF64, GLRD64, GWXJ13.
# Each release is its own app: app ID io.github.typingturtle.redthree for the USA disc, with
# .glrp64 (etc.) added for the others, so they install side by side with their own data
# folders; the launcher name says which (Red Three, Red Three EU, ...). -ExtraCode: the folder
# tools\extract_resource_code.py made from the same disc (R2_EXTRA_CODE: the cinematics' code).
# -Abi x86_64: for the Android Emulator's x86-64 system images on a PC (no prebuilt Dawn for
# that: Dawn is built from source, which takes long the first time). Default arm64-v8a (phones).
# Needs: the Android SDK (ANDROID_HOME, else %LOCALAPPDATA%\Android\Sdk) with an NDK (r27 or
# newer), build-tools, platforms;android-35 and a CMake 3.25+ (the SDK's newest, else the one on
# PATH); a JDK 17+ (JAVA_HOME, else Android Studio's, else javac on PATH); Python 3 (zip and
# notices); Git (Aurora's patches). The recompiler runs on this machine: tools\build.ps1 builds
# one (r2recomp.exe).
# PGO (off by default), with Android's own profiles (the Windows release's are LLVM 19's, which
# the NDK's clang 18 cannot read; cmake/r2_lto_pgo.cmake):
# -PgoGen: the instrumented app, for training: its own build folder (...-pgogen) and APK
# (RedThree-<ID>-android-<abi>-pgogen.apk), the same app ID. It writes red_three-<pid>.profraw
# into Android/data/<app ID>/files every 30 s (-Env "R2_PGO_WRITE_SECS=10;R2_PGO_QUIT_AT=<n>":
# src/runtime/pgo.cpp); tools\pgo_android.ps1 pulls them with adb and merges them with the NDK's
# llvm-profdata.
# -PgoUse <file.profdata>: the build optimized with that profile; "auto": pgo\android\
# red_three[_eu|_jp][-<arm64|x86_64>].profdata by -Game (France and Germany use Europe's) and
# -Abi (the file without the ABI when there is none for it). The build then counts, from the
# compiler's per-file warnings, the functions the profile covers (R2_PGO_REPORT; written to
# <build folder>\pgo_report.txt).
# Signing: -Keystore, its password in <keystore without .jks>.password.txt; by default
# %USERPROFILE%\.android\redthree-release.jks, created on first use. Keep that file: Android
# installs an update only when it is signed with the same key.
param(
    [string]$Disc = "",
    [ValidateSet("GLRE64", "GLRP64", "GLRF64", "GLRD64", "GWXJ13")]
    [string]$Game = "GLRE64",
    [string]$ExtraCode = "",
    [ValidateSet("arm64-v8a", "x86_64")]
    [string]$Abi = "arm64-v8a",
    [string]$AppId = "",
    [string[]]$CMakeArgs = @(),
    [string]$HostRecomp = "",
    [string]$VersionName = "",
    [int]$VersionCode = 0,  # 0: from the version name (0.3.2 -> 30200, 0.3.2.1 -> 30201)
    [string]$Out = "",
    [string]$Keystore = "",
    [string]$BuildDir = "",
    [string]$Config = "RelWithDebInfo",
    [string]$Env = "",   # "R2_WATCHDOG=5;R2_IRQ_LOG=1": environment for the app (SDL's SDL_ENV.* meta-data; debugging)
    [switch]$Configure,
    [switch]$PgoGen,      # the instrumented app, for a training run (PGO)
    [string]$PgoUse = ""  # optimize with this profile (.profdata from tools\pgo_android.ps1), or "auto"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$gameLc = $Game.ToLowerInvariant()
$abiShort = if ($Abi -eq "x86_64") { "x86_64" } else { "arm64" }
if ($PgoGen -and $PgoUse) { throw "-PgoGen and -PgoUse: one or the other (a build to train, or one using a profile)" }
$pgoTag = if ($PgoGen) { "-pgogen" } else { "" }
# one build folder per release and ABI (each has its own generated code and CMake cache); the
# instrumented build its own, so switching does not recompile the generated code both ways
$build = if ($BuildDir) { $BuildDir } else { Join-Path $root "build\android-$gameLc-$abiShort$pgoTag" }
if (-not $Out) { $Out = Join-Path $root "build\RedThree-$Game-android-$abiShort$pgoTag.apk" }
if (-not $AppId) { $AppId = "io.github.typingturtle.redthree" + $(if ($Game -ne "GLRE64") { ".$gameLc" } else { "" }) }
$label = @{ GLRE64 = "Red Three"; GLRP64 = "Red Three EU"; GLRF64 = "Red Three FR"; GLRD64 = "Red Three DE"; GWXJ13 = "Red Three JP" }[$Game]
if (-not $VersionName) { $VersionName = (Get-Content "$root\VERSION" -TotalCount 1).Trim() }
# Android installs an update over an installed app only when its version code is not lower: one
# number that grows with every release, a.b.c[.d] -> a*1000000 + b*10000 + c*100 + d (test builds
# before 0.3.2 had 1)
if (-not $VersionCode) {
    if ($VersionName -notmatch '^(\d+)\.(\d+)(?:\.(\d+))?(?:\.(\d+))?') { throw "-VersionName $VersionName`: not a.b.c; pass -VersionCode" }
    $VersionCode = [int]$Matches[1] * 1000000 + [int]$Matches[2] * 10000 + [int]("0" + $Matches[3]) * 100 + [int]("0" + $Matches[4])
}
$minSdk = 29      # Android 10
$targetSdk = 35
foreach ($a in $CMakeArgs) {
    if ($a -match 'R2_PGO_(USE|GEN|REPORT)') { throw "-CMakeArgs: pass PGO as -PgoGen or -PgoUse <file.profdata>" }
    if ($a -match 'R2_GAME=') { throw "-CMakeArgs: pass the release as -Game (it also picks the app ID and the build folder)" }
}

function Newest([string]$dir) {
    Get-ChildItem $dir -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^\d+(\.\d+)*$' } |
        Sort-Object { [version]($_.Name + $(if ($_.Name -notmatch '\.') { '.0' } else { '' })) } |
        Select-Object -Last 1
}
function WriteUtf8([string]$path, [string]$text) {  # (no byte order mark, which Windows PowerShell's utf8 writes)
    [IO.File]::WriteAllText($path, $text, (New-Object Text.UTF8Encoding $false))
}
# A tool's success is its exit code, not its stderr. Windows PowerShell 5.1 turns each stderr line
# of a native program into an error record when the script's own output is captured (a log,
# 2>&1, a remote or agent shell); under "Stop" the first one (a CMake deprecation warning, a
# javac note) would end the build. So: "Continue" around the call, and when stderr is
# redirected, the lines passed on as plain text.
function Run([string]$exe, [string[]]$a) {
    $eap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        if ([Console]::IsErrorRedirected) { & $exe @a 2>&1 | ForEach-Object { "$_" } } else { & $exe @a }
    } finally { $ErrorActionPreference = $eap }
    if ($LASTEXITCODE) { throw "$(Split-Path -Leaf $exe) failed ($LASTEXITCODE)" }
}
# As Run, and the output's lines returned too (shown as they come)
function RunCapture([string]$exe, [string[]]$a) {
    $lines = New-Object System.Collections.Generic.List[string]
    $eap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try { & $exe @a 2>&1 | ForEach-Object { $t = "$_"; $lines.Add($t); Write-Host $t } } finally { $ErrorActionPreference = $eap }
    if ($LASTEXITCODE) { throw "$(Split-Path -Leaf $exe) failed ($LASTEXITCODE)" }
    return , $lines
}
# -PgoUse: the profile's coverage, from clang's per-file warnings in the build's output
# (R2_PGO_REPORT, cmake/r2_lto_pgo.cmake). Ninja prints each compile's line ("[n/m] Building CXX
# object CMakeFiles/r2game.dir/gen/code_000.cpp.o") and then that compile's warnings; a file
# with no warning matched entirely.
function PgoReport($lines, [string]$reportFile) {
    $t = @{}
    foreach ($k in "r2game", "red_two") { $t[$k] = @{ files = 0; reported = 0; unprofiled = 0; funcs = 0; mismatched = 0; missing = 0 } }
    $cur = $null; $per = [ordered]@{}
    foreach ($l in $lines) {
        if ($l -match '^\[\d+/\d+\] Building (?:C|CXX) object CMakeFiles[/\\](r2game|red_two)\.dir[/\\](.+)\.o(bj)?$') {
            $cur = @{ target = $Matches[1]; file = $Matches[2]; n = 0; m = 0; k = 0; unprofiled = $false }
            $t[$cur.target].files++
            continue
        }
        if ($l -match '^\[\d+/\d+\] ') { $cur = $null; continue }
        if (-not $cur) { continue }
        if ($l -match 'profile data may be out of date: of (\d+) functions?, (\d+) (?:has|have) mismatched') {
            $cur.n = [int]$Matches[1]; $cur.m = [int]$Matches[2]; $per[$cur.file] = $cur
        } elseif ($l -match 'profile data may be incomplete: of (\d+) functions?, (\d+) (?:has|have) no data') {
            $cur.n = [int]$Matches[1]; $cur.k = [int]$Matches[2]; $per[$cur.file] = $cur
        } elseif ($l -match 'no profile data available for file') {
            $cur.unprofiled = $true; $per[$cur.file] = $cur
        }
    }
    foreach ($f in $per.Values) {
        $x = $t[$f.target]
        if ($f.unprofiled) { $x.unprofiled++ } else { $x.reported++; $x.funcs += $f.n; $x.mismatched += $f.m; $x.missing += $f.k }
    }
    $out = @()
    foreach ($k in "r2game", "red_two") {
        $x = $t[$k]
        $what = if ($k -eq "r2game") { "generated game code (r2game)" } else { "runtime (red_two)" }
        if (-not $x.files) { $out += "PGO ${what}: nothing recompiled (no report; the profile is unchanged since the last build)"; continue }
        $full = $x.files - $x.reported - $x.unprofiled
        $fmt = "PGO {0}: {1} files compiled with the profile: {2} matched entirely; {3} with no profile data at all; " +
            "{4} partly: of their {5} functions {6} matched, {7} out of date (code differs: ignored), {8} not in the profile"
        $out += $fmt -f $what, $x.files, $full, $x.unprofiled, $x.reported, $x.funcs, ($x.funcs - $x.mismatched - $x.missing), $x.mismatched, $x.missing
    }
    $detail = @($per.Values | ForEach-Object {
        if ($_.unprofiled) { "$($_.target) $($_.file): no profile data" }
        else { "$($_.target) $($_.file): of $($_.n) functions $($_.m) out of date, $($_.k) not in the profile" } })
    WriteUtf8 $reportFile ((@($out) + "" + "files with warnings:" + $detail) -join "`r`n")
    $out | ForEach-Object { Write-Host $_ }
    Write-Host "(per file: $reportFile)"
}

# --- tools ------------------------------------------------------------------------------------
$sdk = @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, "$env:LOCALAPPDATA\Android\Sdk") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $sdk) { throw "Android SDK not found (set ANDROID_HOME)" }
$ndk = if ($env:ANDROID_NDK_HOME -and (Test-Path $env:ANDROID_NDK_HOME)) { $env:ANDROID_NDK_HOME } else { (Newest "$sdk\ndk").FullName }
if (-not $ndk) { throw "no NDK in $sdk\ndk (sdkmanager `"ndk;27.3.13750724`")" }
$ndkMajor = if ((Split-Path -Leaf $ndk) -match '^(\d+)\.') { [int]$Matches[1] } else { 0 }  # (0: a folder not named by version)
if ($ndkMajor -and $ndkMajor -lt 27) { throw "NDK $(Split-Path -Leaf $ndk) is too old: r27 or newer (sdkmanager `"ndk;27.3.13750724`")" }
$bt = (Newest "$sdk\build-tools").FullName
if (-not $bt) { throw "no build-tools in $sdk" }
$androidJar = "$sdk\platforms\android-$targetSdk\android.jar"
if (-not (Test-Path $androidJar)) { throw "missing $androidJar (sdkmanager `"platforms;android-$targetSdk`")" }
# CMake: the SDK's newest if it is 3.25 or newer (CMakeLists.txt's minimum; the SDK Manager's
# default 3.22.1 is older), else the one on PATH
$sdkCmake = (Newest "$sdk\cmake").FullName
if ($sdkCmake -and [version]((Split-Path -Leaf $sdkCmake) -replace '^(\d+\.\d+).*$', '$1') -lt [version]"3.25") { $sdkCmake = $null }
$cmake = if ($sdkCmake) { "$sdkCmake\bin\cmake.exe" } else { (Get-Command cmake -ErrorAction SilentlyContinue).Source }
if (-not $cmake) { throw "no CMake 3.25 or newer (sdkmanager `"cmake;3.31.1`")" }
# Ninja: the chosen CMake's, else any SDK CMake's (3.22.1's will do), else the one on PATH
$ninja = @(@($sdkCmake) + @(Get-ChildItem "$sdk\cmake" -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | ForEach-Object { $_.FullName }) |
    Where-Object { $_ -and (Test-Path "$_\bin\ninja.exe") } | ForEach-Object { "$_\bin\ninja.exe" }) | Select-Object -First 1
if (-not $ninja) { $ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source }
if (-not $ninja) { throw "no Ninja (the SDK's CMake has one: sdkmanager `"cmake;3.31.1`")" }
$javacPath = (Get-Command javac -ErrorAction SilentlyContinue).Source
$jdk = @($env:JAVA_HOME, "$env:ProgramFiles\Android\Android Studio\jbr", $(if ($javacPath) { Split-Path -Parent (Split-Path -Parent $javacPath) })) |
    Where-Object { $_ -and (Test-Path "$_\bin\javac.exe") } | Select-Object -First 1
if (-not $jdk) { throw "no JDK 17+ (set JAVA_HOME)" }
# d8.bat and apksigner.bat find Java themselves (JAVA_HOME, else PATH): the same JDK for them
$env:JAVA_HOME = $jdk
$env:PATH = "$jdk\bin;$env:PATH"
# Python 3.8+, checked now rather than after the hours of native build that come before its
# first use: "python" can be the Microsoft Store's stand-in (WindowsApps), which only says to
# install Python and exits with an error; then python3, then the py launcher (py -3)
$python = $null; $pyPre = @()
foreach ($c in @(@("python"), @("python3"), @("py", "-3"))) {
    $exe = (Get-Command $c[0] -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source
    if (-not $exe) { continue }
    $pre = @($c | Select-Object -Skip 1)
    $eap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
    $v = & $exe @pre -c "import sys; print('%d.%d' % sys.version_info[:2]); sys.exit(0 if sys.version_info >= (3, 8) else 1)" 2>$null
    $ok = $LASTEXITCODE -eq 0
    $ErrorActionPreference = $eap
    if ($ok) { $python = $exe; $pyPre = $pre; break }
    Write-Host "note: $exe $($pre -join ' ') is not a usable Python 3.8+ ($v)"
}
if (-not $python) { throw "no Python 3.8 or newer (python, python3 or py -3; not the Microsoft Store's stand-in)" }
if (-not $HostRecomp) {
    # (the recompiler is the same for every release: any Windows build folder's will do)
    foreach ($c in @("$root\build\release-win\r2recomp.exe", "$root\build\rs\r2recomp.exe", "$root\build\windows\r2recomp.exe")) { if (Test-Path $c) { $HostRecomp = $c; break } }
}
if (-not $HostRecomp -or -not (Test-Path $HostRecomp)) { throw "no r2recomp.exe for this machine: run tools\build.ps1 first or pass -HostRecomp" }
$HostRecomp = (Resolve-Path $HostRecomp).Path
# PGO: the NDK's llvm-profdata (its version is the NDK clang's, which a profile has to match)
$profdata = "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-profdata.exe"
if ($PgoUse -eq "auto") {
    $pgoBase = @{ GLRE64 = "red_three"; GLRP64 = "red_three_eu"; GLRF64 = "red_three_eu"; GLRD64 = "red_three_eu"; GWXJ13 = "red_three_jp" }[$Game]
    $PgoUse = @("$root\pgo\android\$pgoBase-$abiShort.profdata", "$root\pgo\android\$pgoBase.profdata") | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $PgoUse) { throw "-PgoUse auto: no pgo\android\$pgoBase-$abiShort.profdata or pgo\android\$pgoBase.profdata (tools\pgo_android.ps1 makes one)" }
}
if ($PgoUse) {
    if (-not (Test-Path $PgoUse -PathType Leaf)) { throw "-PgoUse: no profile $PgoUse" }
    $PgoUse = (Resolve-Path $PgoUse).Path
    if (-not (Test-Path $profdata)) { throw "no llvm-profdata in the NDK ($profdata)" }
    # readable by this NDK? (a Windows release profile, LLVM 19, is not: "unsupported version")
    $show = RunCapture $profdata @("show", $PgoUse)
    $total = ($show | Select-String '^Total functions: (\d+)').Matches | ForEach-Object { $_.Groups[1].Value } | Select-Object -First 1
    Write-Host "PGO profile $PgoUse`: $total functions (this NDK's llvm-profdata reads it)"
}
Write-Host "NDK $ndk; build-tools $bt; CMake $cmake; JDK $jdk; Python $python $($pyPre -join ' ')"
Write-Host "$label ($Game, $Abi): app ID $AppId, version $VersionName ($VersionCode), build folder $build"

# --- Aurora's patches (as tools\build.ps1) ----------------------------------------------------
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

# --- libmain.so -------------------------------------------------------------------------------
if ($Disc) { $Disc = (Resolve-Path $Disc).Path; $Configure = $true }
if ($ExtraCode) { $ExtraCode = (Resolve-Path $ExtraCode).Path; $Configure = $true }
# PGO as asked, also against what the build folder's cache holds from an earlier run (off unless
# -PgoGen or -PgoUse)
$pgoGenValue = if ($PgoGen) { "ON" } else { "OFF" }
if (Test-Path "$build\CMakeCache.txt") {
    $c = Get-Content "$build\CMakeCache.txt"
    $cachedUse = ($c | Select-String '^R2_PGO_USE:[A-Z]+=(.*)$').Matches | ForEach-Object { $_.Groups[1].Value } | Select-Object -First 1
    $cachedGen = ($c | Select-String '^R2_PGO_GEN:[A-Z]+=(.*)$').Matches | ForEach-Object { $_.Groups[1].Value } | Select-Object -First 1
    $wantUse = if ($PgoUse) { $PgoUse.Replace('\', '/') } else { "" }
    if ("$cachedUse".Replace('\', '/') -ne $wantUse -or "$cachedGen" -ne $pgoGenValue) { $Configure = $true }
}
if ($Configure -or -not (Test-Path "$build\build.ninja")) {
    # NDK r27's libc++ has std::jthread / std::stop_token, which Aurora uses, only as
    # experimental, and no std::atomic_ref (android/compat/libcxx_compat.h). The flags go in
    # through an initial cache script (cmake -C), so the header's path can be quoted for a
    # folder with spaces: Windows PowerShell 5.1 passes quotes inside an argument unescaped.
    New-Item -ItemType Directory -Force $build | Out-Null
    $compat = "$($root.Replace('\', '/'))/android/compat/libcxx_compat.h"
    WriteUtf8 "$build\android_flags.cmake" "set(CMAKE_CXX_FLAGS `"-fexperimental-library -include \`"$compat\`"`" CACHE STRING `"`" FORCE)`n"
    $a = @("-C", "$build\android_flags.cmake", "-S", $root, "-B", $build, "-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=$ninja", "-DCMAKE_BUILD_TYPE=$Config",
        "-DCMAKE_TOOLCHAIN_FILE=$ndk\build\cmake\android.toolchain.cmake", "-DANDROID_ABI=$Abi",
        "-DANDROID_PLATFORM=android-$minSdk", "-DANDROID_STL=c++_static", "-DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON",
        "-DR2_HOST_RECOMP=$HostRecomp", "-DAURORA_SDL3_PROVIDER=vendor", "-DAURORA_SDL3_LINKAGE=static",
        "-DAURORA_DAWN_PROVIDER=auto", "-DAURORA_DAWN_LINKAGE=static")
    $a += "-DR2_FLAT_CALLS=ON"  # (said outright: a build folder from before 0.3.2 has it OFF in its cache)
    $a += "-DR2_GAME=$Game"
    $a += @("-DR2_PGO_GEN=$pgoGenValue", "-DR2_PGO_USE=$($PgoUse.Replace('\', '/'))", "-DR2_PGO_REPORT=$(if ($PgoUse) { 'ON' } else { 'OFF' })")
    if ($Disc) { $a += "-DR2_DOL=$Disc" }
    if ($ExtraCode) { $a += "-DR2_EXTRA_CODE=$ExtraCode" }
    # -CMakeArgs "-DA=1 -DB=2" arrives as one string when run with powershell -File: split it
    # before each -D (a value may still contain spaces), as tools\build.ps1 does
    foreach ($c in $CMakeArgs) { $a += ($c.Trim() -split '\s+(?=-D)' | Where-Object { $_ }) }
    Run $cmake $a
}
$cache = Get-Content "$build\CMakeCache.txt"
if (-not ($cache | Select-String '^R2_EXTRA_CODE:PATH=.+$')) {
    Write-Host "note: no -ExtraCode (R2_EXTRA_CODE): the cinematics' code from the game's resources is not recompiled (tools\extract_resource_code.py)"
}
if ($PgoUse) {
    $buildOut = RunCapture $cmake @("--build", $build, "--target", "red_two")
    PgoReport $buildOut "$build\pgo_report.txt"
} else {
    Run $cmake @("--build", $build, "--target", "red_two")
}
$so = "$build\libmain.so"
if (-not (Test-Path $so)) { throw "no $so" }

# --- APK ----------------------------------------------------------------------------------------
$stage = "$build\apk"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force "$stage\classes", "$stage\dex", "$stage\lib\$Abi", "$stage\assets" | Out-Null

# native code: debug info stripped (the dynamic symbols stay for crash call stacks; the
# unstripped $so is the one to symbolize with)
Run "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe" @("--strip-debug", "-o", "$stage\lib\$Abi\libmain.so", $so)

# Java: SDL's activity (the copy matching the SDL built in), Aurora's surface, the app's activity
# (Red Two's, in its own Java package: the app ID is set at aapt2 link below)
$cache = Get-Content "$build\CMakeCache.txt"
$sdlJava = ($cache | Select-String '^AURORA_SDL3_JAVA_SOURCE_DIR:INTERNAL=(.*)$').Matches[0].Groups[1].Value
$auroraJava = ($cache | Select-String '^AURORA_ANDROID_JAVA_SOURCE_DIR:INTERNAL=(.*)$').Matches[0].Groups[1].Value
$sources = @(Get-ChildItem -Recurse -Filter *.java $sdlJava, $auroraJava, "$root\android\java" | ForEach-Object { $_.FullName })
$sources | Set-Content -Encoding ascii "$stage\sources.txt"
Run "$jdk\bin\javac.exe" @("-source", "11", "-target", "11", "-Xlint:-options", "-nowarn", "-encoding", "UTF-8",
    "-classpath", $androidJar, "-d", "$stage\classes", "@$stage\sources.txt")
Run "$jdk\bin\jar.exe" @("cf", "$stage\classes.jar", "-C", "$stage\classes", ".")
Run "$bt\d8.bat" @("--release", "--min-api", "$minSdk", "--lib", $androidJar, "--output", "$stage\dex", "$stage\classes.jar")
if (-not (Test-Path "$stage\dex\classes.dex")) { throw "d8 made no classes.dex (its Java: $jdk)" }

# assets: the licenses
Copy-Item "$root\LICENSE" "$stage\assets\LICENSE.txt"
Run $python ($pyPre + @("$root\tools\third_party_notices.py", $build, "$stage\assets\THIRD_PARTY_NOTICES.txt"))

# manifest (-Env: environment variables SDL sets before the program starts), resources, assets
$manifest = "$root\android\AndroidManifest.xml"
if ($Env) {
    $meta = ($Env -split ';' | Where-Object { $_ -match '^([^=]+)=(.*)$' } | ForEach-Object {
        "        <meta-data android:name=`"SDL_ENV.$($Matches[1])`" android:value=`"$($Matches[2])`" />" }) -join "`n"
    WriteUtf8 "$stage\AndroidManifest.xml" ((Get-Content -Raw $manifest).Replace("    </application>", "$meta`n    </application>"))
    $manifest = "$stage\AndroidManifest.xml"
    Write-Host "app environment: $Env"
}
# resources with this release's launcher name
Copy-Item -Recurse "$root\android\res" "$stage\res"
$strings = "$stage\res\values\strings.xml"
WriteUtf8 $strings ((Get-Content -Raw $strings) -replace '(<string name="app_name">)[^<]*(</string>)', "`${1}$label`${2}")
Run "$bt\aapt2.exe" @("compile", "--dir", "$stage\res", "-o", "$stage\res.zip")
# --rename-manifest-package: the app ID (the manifest's package, Red Two's Java package, stays
# the classes' package; aapt2 writes the activities' names out in full before renaming)
Run "$bt\aapt2.exe" @("link", "-o", "$stage\base.apk", "-I", $androidJar, "--manifest", $manifest,
    "--min-sdk-version", "$minSdk", "--target-sdk-version", "$targetSdk", "--version-code", "$VersionCode",
    "--version-name", $VersionName, "--rename-manifest-package", $AppId, "-A", "$stage\assets", "$stage\res.zip")

# classes.dex and the library into it (Python's zipfile appends without touching aapt2's entries)
$zipScript = @'
import sys, zipfile
apk, dex, so, abi = sys.argv[1:5]
with zipfile.ZipFile(apk, "a", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.write(dex, "classes.dex")
    z.write(so, "lib/" + abi + "/libmain.so")
'@
$zipScript | Set-Content -Encoding ascii "$stage\addfiles.py"
Run $python ($pyPre + @("-I", "$stage\addfiles.py", "$stage\base.apk", "$stage\dex\classes.dex", "$stage\lib\$Abi\libmain.so", $Abi))
Run "$bt\zipalign.exe" @("-f", "-p", "4", "$stage\base.apk", "$stage\aligned.apk")

# signing
if (-not $Keystore) { $Keystore = "$env:USERPROFILE\.android\redthree-release.jks" }
$keyAlias = "redthree"
$pwFile = [IO.Path]::ChangeExtension($Keystore, $null).TrimEnd('.') + ".password.txt"
$keyDir = Split-Path -Parent $Keystore
if ($keyDir) { New-Item -ItemType Directory -Force $keyDir | Out-Null }  # (%USERPROFILE%\.android may not exist yet)
if (-not (Test-Path $Keystore)) {
    if (-not (Test-Path $pwFile)) {
        $bytes = New-Object byte[] 24
        [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
        [Convert]::ToBase64String($bytes).Replace('/', '_').Replace('+', '-') | Set-Content -NoNewline -Encoding ascii $pwFile
    }
    Write-Host "creating the signing key $Keystore (password in $pwFile; keep both)"
    Run "$jdk\bin\keytool.exe" @("-genkeypair", "-keystore", $Keystore, "-alias", $keyAlias, "-keyalg", "RSA", "-keysize", "4096",
        "-validity", "36500", "-dname", "CN=Red Three", "-storepass:file", $pwFile, "-keypass:file", $pwFile)
}
if (-not (Test-Path $pwFile)) { throw "no password file $pwFile for $Keystore" }
# (the key's password is the store's: PKCS12, as keytool makes it)
Run "$bt\apksigner.bat" @("sign", "--ks", $Keystore, "--ks-key-alias", $keyAlias, "--ks-pass", "file:$pwFile",
    "--out", $Out, "$stage\aligned.apk")
Run "$bt\apksigner.bat" @("verify", $Out)
"{0}: {1:N0} MB (version {2}, code {3})" -f $Out, ((Get-Item $Out).Length / 1MB), $VersionName, $VersionCode
if ($PgoGen) {
    Write-Host "PGO training build ($AppId): install it (adb install -r `"$Out`"), play, and the app writes"
    Write-Host "  /sdcard/Android/data/$AppId/files/red_three-<pid>.profraw every 30 s. Then:"
    Write-Host "  powershell -ExecutionPolicy Bypass -File tools\pgo_android.ps1 -Game $Game -Abi $Abi"
}
