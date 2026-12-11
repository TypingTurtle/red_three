# Packs a Windows build into a zip: the program, its symbols (crash call stacks in the session
# logs), the DLLs next to it, the license and a short readme.
#   powershell -ExecutionPolicy Bypass -File tools\make_release_win.ps1 [-BuildDir build\windows] [-Out build\RedThree-windows-x64.zip]
# The build folder must be a Rebel Strike build (R2_GAME=GLRE64, or GLRP64/GLRF64/GLRD64/GWXJ13 for
# the other releases; their zips carry the ID: RedThree-GLRP64-windows-x64.zip).
# The program holds the recompiled game: the zip is for the person whose disc it was built from.
#
# -Experimental: the Experimental VR download (Windows only), from a build configured with
# -DR2_EXPERIMENTAL=ON -DR2_RELEASE=OFF (it never checks for or installs updates). Named
# RedThree-ExperimentalVR-<ID>-win.zip for every disc, USA included; folder "Red Three Experimental VR".
# Why that name: the 0.3.1 updater takes any asset ending in -windows-x64.zip and 0.3.2's only its own
# exact name, so neither can take it. RecompLauncher scores names by words: "win" is a Windows word and
# there is no 64-bit word, so on Windows it scores below the USA zip (RedThree-windows-x64.zip: Windows
# and x64 words) and is never the launcher's pick, even in the same release; on Linux and macOS a Windows
# word makes it no build at all. ("pc" or "windowspc" would not do: "pc" scores like "win", and
# "windowspc" names no system, so a Linux launcher could take it.) The zip's recomplauncher.json names
# another project (red_three-experimental), so the launcher never takes this folder for Red Three's.
# It needs openxr_loader.dll (64-bit) and openxr_loader_LICENSE.txt (the loader's license) in the build
# folder, checks that the generated code is this release's and has the VR line's hooks, and that the
# disc image the code was generated from is this release's.
#   powershell -ExecutionPolicy Bypass -File tools\make_release_win.ps1 -Experimental -BuildDir <tree>\build\rs -ExpectGame GLRP64
param(
    [string]$BuildDir = "",
    [string]$Out = "",
    [switch]$Experimental,
    [string]$ExpectGame = ""  # (optional: refuse a build of another release than this one)
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root "build\windows" }
$cache = Join-Path $BuildDir "CMakeCache.txt"
$game = ""
$m = Select-String -Path $cache -Pattern '^R2_GAME:[A-Z]*=([A-Z0-9]+)'
if ($m) { $game = $m.Matches[0].Groups[1].Value }
$regions = @{ GLRE64 = "USA"; GLRP64 = "Europe"; GLRF64 = "France"; GLRD64 = "Germany"; GWXJ13 = "Japan" }
if (-not $regions.ContainsKey($game)) {
    throw "$BuildDir is not a Rebel Strike build (R2_GAME=GLRE64, GLRP64, GLRF64, GLRD64 or GWXJ13): R2_GAME=$game"
}
if ($ExpectGame -and $ExpectGame -ne $game) { throw "$BuildDir is a build of $game, not of $ExpectGame" }
$Region = $regions[$game]
$App = "Red Three"; $Exe = "red_three"; $Zip = if ($game -eq "GLRE64") { "RedThree" } else { "RedThree-$game" }
if ($Experimental) {
    $App = "Red Three Experimental VR"
    if (-not $Out) { $Out = Join-Path $root "build\RedThree-ExperimentalVR-$game-win.zip" }
    $outName = Split-Path -Leaf $Out
    # (the rule above: never a name an updater or RecompLauncher could take for a main build)
    if ($outName -notmatch '^RedThree-ExperimentalVR-(GLRE64|GLRP64|GLRF64|GLRD64|GWXJ13)-win\.zip$' -or $Matches[1] -ne $game) {
        throw "-Out ${outName}: an Experimental zip is named RedThree-ExperimentalVR-$game-win.zip (see the top of this script)"
    }
    if (-not (Select-String -Path $cache -Pattern '^R2_EXPERIMENTAL:BOOL=ON' -Quiet)) {
        throw "$BuildDir is not an Experimental build (-DR2_EXPERIMENTAL=ON): it would check for updates and call itself $(Get-Content (Join-Path $root 'VERSION') -TotalCount 1)"
    }
    if (Select-String -Path $cache -Pattern '^R2_RELEASE:BOOL=ON' -Quiet) {
        throw "$BuildDir is a release build (-DR2_RELEASE=ON): an Experimental build must not install updates"
    }
    # The generated code: made with this release's config and the VR line's hooks. FramePattern is one of
    # the VR line's hooks and sits at another address in each release's main.dol.
    $config = if ($game -eq "GLRF64" -or $game -eq "GLRD64") { "GLRP64" } else { $game }
    $sym = Select-String -Path (Join-Path $root "config\$config\symbols.txt") -Pattern '^([0-9a-fA-F]{8})\s+FramePattern\b'
    if (-not $sym) { throw "config\$config\symbols.txt has no FramePattern: this source is not the VR line" }
    $want = "f_" + $sym.Matches[0].Groups[1].Value.ToUpper() + "_orig(c);"
    $funcs = Join-Path $BuildDir "gen\funcs.h"
    if (-not (Test-Path $funcs)) { throw "no ${funcs}: not a built tree" }
    $line = Select-String -Path $funcs -Pattern 'inline void orig_FramePattern\(Ctx& c\) \{ (\S+) \}' | Select-Object -First 1
    if (-not $line -or $line.Matches[0].Groups[1].Value -ne $want) {
        throw "$funcs is not $game's code with the VR line's hooks (orig_FramePattern should call $want): regenerate it from this release's disc"
    }
    # The disc image the code was generated from (when this tree ran the recompiler itself): its ID
    # (the first 6 bytes of a .iso / .gcm, at 0x58 in a .rvz / .wia, the copy of the disc header)
    $gf = Select-String -Path $cache -Pattern '^R2_GEN_FROM:[A-Z]*=(.+)$'
    $dol = Select-String -Path $cache -Pattern '^R2_DOL:[A-Z]*=(.+)$'
    if ($gf) {
        Write-Warning ("generated code copied from {0}: its disc is known only by the check above" -f $gf.Matches[0].Groups[1].Value)
    } elseif ($dol -and $dol.Matches[0].Groups[1].Value -match '\.(iso|gcm|rvz|wia)$') {
        $img = $dol.Matches[0].Groups[1].Value
        $at = if ($img -match '\.(rvz|wia)$') { 0x58 } else { 0 }
        $fs = [IO.File]::OpenRead($img)
        try { $b = New-Object byte[] 6; [void]$fs.Seek($at, 0); [void]$fs.Read($b, 0, 6) } finally { $fs.Close() }
        $id = [Text.Encoding]::ASCII.GetString($b)
        if ($id -ne $game) { throw "the disc image $img is $id, not $game" }
        "disc image: $img ($id)"
    } else {
        Write-Warning "R2_DOL is not a disc image: its release is known only by the check above"
    }
    # VR: the OpenXR loader (Khronos, loaded at run time: vr/openxr.cpp) next to the program, 64-bit,
    # and its license
    $loader = Join-Path $BuildDir "openxr_loader.dll"
    if (-not (Test-Path $loader)) { throw "no openxr_loader.dll in $BuildDir (OpenXR-SDK-Source release openxr_loader_windows-<version>.zip, x64\bin)" }
    $fs = [IO.File]::OpenRead($loader)
    try {
        $b = New-Object byte[] 0x400; [void]$fs.Read($b, 0, $b.Length)
        $pe = [BitConverter]::ToInt32($b, 0x3C)
        $machine = if ($pe -gt 0 -and $pe -lt 0x3FA) { [BitConverter]::ToUInt16($b, $pe + 4) } else { 0 }
    } finally { $fs.Close() }
    if ($machine -ne 0x8664) { throw ("$loader is not a 64-bit Windows DLL (machine 0x{0:X4})" -f $machine) }
    $loaderLicense = Join-Path $BuildDir "openxr_loader_LICENSE.txt"
    # (the loader is Apache-2.0 and compiles in JsonCpp, so both licenses must be in the file)
    if (-not (Test-Path $loaderLicense) -or -not (Select-String -Path $loaderLicense -Pattern 'Apache License' -SimpleMatch -Quiet) -or
        -not (Select-String -Path $loaderLicense -Pattern 'JsonCpp' -SimpleMatch -Quiet)) {
        throw "no openxr_loader_LICENSE.txt in ${BuildDir}: the license of the OpenXR loader (the OpenXR SDK's Apache-2.0 LICENSE and JsonCpp's LICENSE)"
    }
} else {
if (-not $Out) { $Out = Join-Path $root "build\$Zip-windows-x64.zip" }
# Downloads install newer releases themselves (update.cpp) only when built with -DR2_RELEASE=ON
# (powershell -File tools\build.ps1 -BuildDir build\release-win -Configure -CMakeArgs -DR2_RELEASE=ON).
if (-not (Select-String -Path $cache -Pattern '^R2_RELEASE:BOOL=ON' -Quiet)) {
    throw "$BuildDir is not a release build (-DR2_RELEASE=ON): its downloads could not update themselves"
}
}
# A Windows release is profile-optimized (cmake/r2_lto_pgo.cmake R2_PGO_AUTO): a build that ended up without its
# profile (e.g. a clang of another version than the profiles') is refused unless PGO was turned off on purpose
$pgoOff = Select-String -Path $cache -Pattern '^R2_PGO_AUTO:BOOL=OFF' -Quiet
$pgo = Select-String -Path $cache -Pattern '^R2_PGO_APPLIED:INTERNAL=(.+)$'
if (-not $pgo -and -not $pgoOff) {
    throw "$BuildDir has no PGO profile (see the R2_PGO_AUTO message when it was configured): configure it again with a matching clang, or -DR2_PGO_AUTO=OFF to release without"
}
$stage = Join-Path $root $(if ($Experimental) { "build\release-windows-experimental\$App" } else { "build\release-windows\$App" })
if (Test-Path (Split-Path $stage)) { Remove-Item -Recurse -Force (Split-Path $stage) }
New-Item -ItemType Directory -Force $stage | Out-Null

Copy-Item (Join-Path $BuildDir "$Exe.exe"), (Join-Path $BuildDir "$Exe.pdb") $stage
Get-ChildItem $BuildDir -Filter *.dll | Copy-Item -Destination $stage
if ($Experimental) { Copy-Item $loaderLicense $stage }

# The Visual C++ runtime the build was made with, next to the program (Microsoft's app-local
# deployment; the loader takes these before System32's). Without it a PC lacking the runtime got
# "MSVCP140.dll was not found", and one with an older runtime (before 14.40, VS 2022 17.10)
# crashed silently at the first std::mutex lock (issue #14: "it doesn't display anything").
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
# the newest runtime of any Visual Studio here (a newer runtime runs programs built with an older
# toolset; not an older one): its folder is Microsoft.VC143.CRT, Microsoft.VC145.CRT, ...
$crt = $null; $best = $null
foreach ($vs in (& $vswhere -all -products * -property installationPath)) {
    $base = Join-Path $vs "VC\Redist\MSVC"
    if (-not (Test-Path $base)) { continue }
    foreach ($r in Get-ChildItem $base -Directory | Where-Object { $_.Name -match '^14\.' }) {
        $c = Get-ChildItem (Join-Path $r.FullName "x64") -Directory -Filter "Microsoft.VC*.CRT" -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName "msvcp140.dll") } | Select-Object -First 1
        if ($c -and (-not $best -or [version]$r.Name -gt [version]$best.Name)) { $best = $r; $crt = $c.FullName }
    }
}
if (-not $crt) { throw "no Visual C++ runtime (VC\Redist\MSVC\14.*\x64\Microsoft.VC*.CRT) in any Visual Studio" }
$redist = $best
foreach ($dll in "msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll") {
    Copy-Item (Join-Path $crt $dll) $stage
}
"Visual C++ runtime {0} ({1})" -f $redist.Name, (Split-Path -Leaf $crt)

# Portable: settings, the memory card, save states, logs, the shader cache, texture packs and
# codes go into user\ next to red_three.exe (mods.cpp portableDir), so the folder can live anywhere
New-Item -ItemType Directory -Force (Join-Path $stage "user") | Out-Null
@"
$App keeps everything of yours in this folder: settings.ini, input.json (controls), saves\ (the
memory card), states\ (save states), logs\ (a log per session), textures\ (texture packs, laid
out as in Dolphin's Load\Textures), codes.ini, and the shader cache. Move or copy the whole
$App folder and it comes along.

Updating: unzip the new version, then copy this folder over the new one's.
"@ | Set-Content -Encoding utf8 (Join-Path $stage "user\README.txt")
Copy-Item (Join-Path $root "LICENSE") (Join-Path $stage "LICENSE.txt")
# RecompLauncher's profile at the top of the zip, next to the program (Red Three's)
if ($Experimental) {
    # This release's (CMake writes one into the build folder for every release but USA), naming another
    # project: RecompLauncher then never takes the folder for Red Three's (adopt.rs check_folder / guess)
    # and never updates it with the main release.
    $rl = if ($game -eq "GLRE64") { Join-Path $root "recomplauncher.json" } else { Join-Path $BuildDir "recomplauncher.json" }
    if (-not (Test-Path $rl)) { throw "no $rl (CMake writes it for each release when configuring)" }
    $t = [IO.File]::ReadAllText($rl)
    foreach ($r in @(@('"repo": "TypingTurtle/red_three"', '"repo": "TypingTurtle/red_three-experimental"'),
                     @('"name": "Red Three",', '"name": "Red Three Experimental VR",'))) {
        $n = ([regex]::Matches($t, [regex]::Escape($r[0]))).Count
        if ($n -ne 1) { throw "$rl has $n of $($r[0]) (expected 1)" }
        $t = $t.Replace($r[0], $r[1])
    }
    $j = $t | ConvertFrom-Json
    if ($j.repo -ne "TypingTurtle/red_three-experimental" -or @($j.game.check.ids) -join "," -ne $game) {
        throw "the Experimental recomplauncher.json came out wrong: repo $($j.repo), ids $(@($j.game.check.ids) -join ',')"
    }
    [IO.File]::WriteAllText((Join-Path $stage "recomplauncher.json"), $t, (New-Object Text.UTF8Encoding $false))
} else {
Copy-Item (Join-Path $root "recomplauncher.json") $stage
}
# The starter shader list (tools\make_shader_seed.py): Aurora merges it into the player's shader
# cache at every start, so a new install compiles those shaders before the game begins.
$seed = Join-Path $root "build\initial_pipeline_cache.db"
if (Test-Path $seed) { Copy-Item $seed $stage }
else { Write-Warning "no build\initial_pipeline_cache.db: the zip has no starter shader list (python tools\make_shader_seed.py)" }
python (Join-Path $root "tools\third_party_notices.py") $BuildDir (Join-Path $stage "THIRD_PARTY_NOTICES.txt")
if ($LASTEXITCODE) { throw "third_party_notices.py failed" }
@"
Red Three - Star Wars: Rogue Squadron III - Rebel Strike, recompiled for PC
https://github.com/TypingTurtle/red_three

Requirements
  64-bit Windows 10 or 11, a CPU with AVX2 (Intel Haswell / AMD Zen or newer), a graphics card
  with Direct3D 12 or Vulkan.

Your own disc image
  Red Three needs your Rebel Strike disc ($Region, $game) as .iso, .gcm, .rvz or .wia. Start
  red_three.exe and choose it on the launcher's disc page; it remembers it. One next to
  red_three.exe is found by itself.

Playing
  F1 or the controller's Back/View button opens the menu. A second controller plays player 2
  in co-op (or the keyboard, set under Multiplayer in the menu).

Where things are
  user\ next to red_three.exe: settings, the memory card, save states, logs and the shader
  cache. Keep that folder when you update.

Known issues: https://github.com/TypingTurtle/red_three/blob/main/docs/KNOWN_ISSUES.md
  The Microsoft Visual C++ runtime DLLs come with it: nothing to install.
"@ | Set-Content -Encoding utf8 (Join-Path $stage "README.txt")
if ($Experimental) {
    $ver = (Get-Content (Join-Path $root "VERSION") -TotalCount 1).Trim() + "-experimental"
    $usaOnly = if ($game -eq "GLRE64") { "" } else {
        "`n  - The USA-only extras are not in this build: any craft, same craft, the mission timer, player 1's`n    Auto roll / Auto level rows in the menu and the pause menu's per-player assists."
    }
@"
Red Three Experimental VR $ver - $Region disc ($game), Windows

What it is
  A test build of Red Three with VR and two-player modes added, made beside the 0.3.2 release.
  It also has other changes still on test (co-op extras, flight-stick and controller work), so with
  VR off it is close to 0.3.2 but not the same. VR is new and has had little time on real headsets: expect
  problems, and send the log (user\logs) with any report.
  Keep it in a folder of its own: its user\ folder (settings, memory card, save states) is apart
  from the main build's. To bring your main build's saves, copy user\saves\ across.

VR
  Needs a PC VR headset and an OpenXR runtime with Direct3D 12 support. Made with SteamVR: set it
  as the OpenXR runtime (SteamVR settings > OpenXR > "Set SteamVR as OpenXR runtime"). The OpenXR loader (openxr_loader.dll,
  Khronos, license in openxr_loader_LICENSE.txt) is included.
  Turn it on: put the line vr=1 in user\settings.ini (make the file if it is not there yet).
  Start SteamVR with the headset on, then the game. Without a runtime or headset the game plays in its
  window and the log says why.
  In the headset: F3, or Back + a click of the left stick, resets the seated position. Eye height
  and the HUD's size and distance: F1 menu > CONTROLS > VR.

Two-player modes (off by default)
  Headset + monitor: in co-op missions player 1 plays in the headset, player 2 on the monitor.
    F1 menu > CONTROLS > VR > "Two players: headset + monitor" (shown while VR is on), or
    vr_two_player=1 in user\settings.ini. From the next start.
  Two monitors (no VR): each player gets a whole display. F1 menu > DISPLAY > "Two players: two
    monitors" (shown when a second display is connected), or coop_two_monitors=1. From the next start.

Updates
  This build never checks for or installs updates, and the main release's updater and RecompLauncher
  never install it. New Experimental builds are downloaded by hand from the Experimental pre-release.
  To move to a new one: unzip it, then copy this user\ folder over the new one's.

Known limits
  - Windows only: no Linux or Steam Deck build.
  - Both two-player modes are untested with two real players; the European, French, German and
    Japanese builds have been run only briefly.
  - Headset + monitor: player 2 does not see player 1's command cross, only its glow.
  - Headset + monitor: the frame rate in missions can fall below 60 (seen: 47 to 57 with about
    10,000 draws a frame at 4K with 4x anti-aliasing). Lower the resolution or anti-aliasing.
  - Do not add this folder to RecompLauncher as Red Three: it would replace it with the main build.
  - Online play only with the same zip on both PCs.$usaOnly
"@ | Set-Content -Encoding utf8 (Join-Path $stage "README_EXPERIMENTAL.txt")
}

New-Item -ItemType Directory -Force (Split-Path -Parent ([IO.Path]::GetFullPath($Out))) | Out-Null
if (Test-Path $Out) { Remove-Item -Force $Out }
Compress-Archive -Path $stage -DestinationPath $Out -CompressionLevel Optimal
"{0}: {1:N0} MB" -f $Out, ((Get-Item $Out).Length / 1MB)
