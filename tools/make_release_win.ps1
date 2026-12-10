# Packs a Windows build into a zip: the program, its symbols (crash call stacks in the session
# logs), the DLLs next to it, the license and a short readme.
#   powershell -ExecutionPolicy Bypass -File tools\make_release_win.ps1 [-BuildDir build\windows] [-Out build\RedThree-windows-x64.zip]
# The build folder must be a Rebel Strike build (R2_GAME=GLRE64, or GLRP64/GLRF64/GLRD64/GWXJ13 for
# the other releases: RedThree-GLRP64-WindowsPC.zip).
# Only the USA zip's name may end in "-windows-x64.zip": the updater of 0.3.1 and before takes the
# last asset of a release whose name ends that way, and another release's build does not accept the
# USA disc. The other names also avoid the words RecompLauncher reads as Windows or x64, so it never
# gives a USA copy another release's zip (src/runtime/update_asset.h says why, and has the names).
# The program holds the recompiled game: the zip is for the person whose disc it was built from.
param(
    [string]$BuildDir = "",
    [string]$Out = ""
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
$Region = $regions[$game]
$App = "Red Three"; $Exe = "red_three"; $Zip = if ($game -eq "GLRE64") { "RedThree-windows-x64" } else { "RedThree-$game-WindowsPC" }
if (-not $Out) { $Out = Join-Path $root "build\$Zip.zip" }
# Downloads install newer releases themselves (update.cpp) only when built with -DR2_RELEASE=ON
# (powershell -File tools\build.ps1 -BuildDir build\release-win -Configure -CMakeArgs -DR2_RELEASE=ON).
if (-not (Select-String -Path $cache -Pattern '^R2_RELEASE:BOOL=ON' -Quiet)) {
    throw "$BuildDir is not a release build (-DR2_RELEASE=ON): its downloads could not update themselves"
}
# A Windows release is profile-optimized (cmake/r2_lto_pgo.cmake R2_PGO_AUTO): a build that ended up without its
# profile (e.g. a clang of another version than the profiles') is refused unless PGO was turned off on purpose
$pgoOff = Select-String -Path $cache -Pattern '^R2_PGO_AUTO:BOOL=OFF' -Quiet
$pgo = Select-String -Path $cache -Pattern '^R2_PGO_APPLIED:INTERNAL=(.+)$'
if (-not $pgo -and -not $pgoOff) {
    throw "$BuildDir has no PGO profile (see the R2_PGO_AUTO message when it was configured): configure it again with a matching clang, or -DR2_PGO_AUTO=OFF to release without"
}
$stage = Join-Path $root "build\release-windows\$App"
if (Test-Path (Split-Path $stage)) { Remove-Item -Recurse -Force (Split-Path $stage) }
New-Item -ItemType Directory -Force $stage | Out-Null

Copy-Item (Join-Path $BuildDir "$Exe.exe"), (Join-Path $BuildDir "$Exe.pdb") $stage
Get-ChildItem $BuildDir -Filter *.dll | Copy-Item -Destination $stage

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
# RecompLauncher's profile at the top of the zip, next to the program (Red Three's). Another
# release's build folder has its own (CMakeLists.txt writes it: that disc's ID and name).
$rl = Join-Path $BuildDir "recomplauncher.json"
if ($game -eq "GLRE64" -or -not (Test-Path $rl)) {
    if ($game -ne "GLRE64") { throw "$BuildDir has no recomplauncher.json of its own (configure it again): the repository's is the USA release's" }
    $rl = Join-Path $root "recomplauncher.json"
}
Copy-Item $rl $stage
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

New-Item -ItemType Directory -Force (Split-Path -Parent ([IO.Path]::GetFullPath($Out))) | Out-Null
if (Test-Path $Out) { Remove-Item -Force $Out }
Compress-Archive -Path $stage -DestinationPath $Out -CompressionLevel Optimal
"{0}: {1:N0} MB" -f $Out, ((Get-Item $Out).Length / 1MB)
