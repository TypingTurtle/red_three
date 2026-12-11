# PGO for Android: pulls the profiles an instrumented Red Three (tools\build_android.ps1 -PgoGen)
# wrote on a device or the emulator, and merges them with the NDK's llvm-profdata into the
# .profdata a build takes (tools\build_android.ps1 -PgoUse <it>, or -PgoUse auto).
#   powershell -ExecutionPolicy Bypass -File tools\pgo_android.ps1 [-Game GLRE64] [-AppId <id>]
#       [-Abi arm64-v8a|x86_64] [-Out <file.profdata>] [-Serial <adb serial>] [-Add <more .profraw/.profdata>] [-Clear]
# The instrumented app writes red_three-<pid>.profraw (one per run of the app) into
# /sdcard/Android/data/<app ID>/files every 30 s (src/runtime/pgo.cpp). All of them are pulled
# to build\pgo-android\<ID>-<time>\ and merged (several runs add up: Hoth in one, the Trials in
# another). -Clear deletes them on the device afterwards, so the next training starts clean
# (profiles of an older instrumented build would be merged in too).
# -Out: default pgo\android\red_three.profdata (USA), red_three_eu.profdata (Europe, France,
# Germany: one main.dol), red_three_jp.profdata (Japan): the names -PgoUse auto looks for, for
# either ABI. A profile trained on a phone can be kept for arm64 only as
# pgo\android\<name>-arm64.profdata (-Abi arm64-v8a makes that the default -Out; -PgoUse auto
# prefers it for arm64 builds).
# The merge has to be done by the llvm-profdata of the NDK that built the app (the .profraw
# format is the compiler's): the newest NDK in the SDK, as tools\build_android.ps1 picks it.
param(
    [ValidateSet("GLRE64", "GLRP64", "GLRF64", "GLRD64", "GWXJ13")]
    [string]$Game = "GLRE64",
    [ValidateSet("", "arm64-v8a", "x86_64")]
    [string]$Abi = "",   # arm64-v8a: default -Out <name>-arm64.profdata (a phone's profile)
    [string]$AppId = "",
    [string]$Out = "",
    [string]$Serial = "",
    [string[]]$Add = @(),
    [switch]$Clear
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$gameLc = $Game.ToLowerInvariant()
if (-not $AppId) { $AppId = "io.github.typingturtle.redthree" + $(if ($Game -ne "GLRE64") { ".$gameLc" } else { "" }) }
$base = @{ GLRE64 = "red_three"; GLRP64 = "red_three_eu"; GLRF64 = "red_three_eu"; GLRD64 = "red_three_eu"; GWXJ13 = "red_three_jp" }[$Game]
if (-not $Out) { $Out = "$root\pgo\android\$base$(if ($Abi -eq 'arm64-v8a') { '-arm64' } else { '' }).profdata" }

# (as tools\build_android.ps1: a native tool's stderr is not an error, its exit code is)
function Run([string]$exe, [string[]]$a) {
    $eap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try { $o = & $exe @a 2>&1 | ForEach-Object { "$_" } } finally { $ErrorActionPreference = $eap }
    if ($LASTEXITCODE) { $o | ForEach-Object { Write-Host $_ }; throw "$(Split-Path -Leaf $exe) $($a[0]) failed ($LASTEXITCODE)" }
    return $o
}
function Newest([string]$dir) {
    Get-ChildItem $dir -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^\d+(\.\d+)*$' } |
        Sort-Object { [version]($_.Name + $(if ($_.Name -notmatch '\.') { '.0' } else { '' })) } |
        Select-Object -Last 1
}

$sdk = @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, "$env:LOCALAPPDATA\Android\Sdk") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $sdk) { throw "Android SDK not found (set ANDROID_HOME)" }
$ndk = if ($env:ANDROID_NDK_HOME -and (Test-Path $env:ANDROID_NDK_HOME)) { $env:ANDROID_NDK_HOME } else { (Newest "$sdk\ndk").FullName }
if (-not $ndk) { throw "no NDK in $sdk\ndk" }
$profdata = "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-profdata.exe"
if (-not (Test-Path $profdata)) { throw "no llvm-profdata in the NDK ($profdata)" }
$adb = "$sdk\platform-tools\adb.exe"
if (-not (Test-Path $adb)) { $adb = (Get-Command adb -ErrorAction SilentlyContinue).Source }
if (-not $adb) { throw "no adb (sdkmanager `"platform-tools`")" }
$adbPre = if ($Serial) { @("-s", $Serial) } else { @() }

# the app's folder on the device (shared storage: adb can read it; the app needs no permission)
$dir = "/sdcard/Android/data/$AppId/files"
# (one argument for the device's shell: a missing folder lists nothing instead of failing here,
# so the message below says what is wrong)
$names = @(Run $adb ($adbPre + @("shell", "ls $dir 2>/dev/null; exit 0")) | Where-Object { $_ } | ForEach-Object { "$_".Trim() } | Where-Object { $_ -match '^red_three-\d+\.profraw$' })
if (-not $names.Count -and -not $Add.Count) {
    throw "no red_three-*.profraw in $dir (the instrumented app, -PgoGen, writes one 30 s into a game; is it $AppId?)"
}
$local = "$root\build\pgo-android\$Game-$(Get-Date -Format yyyyMMdd-HHmmss)"
New-Item -ItemType Directory -Force $local | Out-Null
$files = @()
foreach ($n in $names) {
    Run $adb ($adbPre + @("pull", "$dir/$n", "$local\$n")) | Out-Null
    $files += "$local\$n"
    Write-Host ("pulled {0} ({1:N1} MB)" -f $n, ((Get-Item "$local\$n").Length / 1MB))
}
foreach ($f in $Add) { $files += (Resolve-Path $f).Path }

$outDir = Split-Path -Parent $Out
if ($outDir) { New-Item -ItemType Directory -Force $outDir | Out-Null }
Run $profdata (@("merge", "-o", $Out) + $files) | ForEach-Object { Write-Host $_ }
$show = Run $profdata @("show", $Out)
$show | ForEach-Object { Write-Host $_ }
Write-Host "merged $($files.Count) profile(s) into $Out"
Write-Host "build with it: tools\build_android.ps1 -Game $Game -Abi <arm64-v8a|x86_64> -PgoUse `"$Out`" (or -PgoUse auto)"

if ($Clear) {
    foreach ($n in $names) { Run $adb ($adbPre + @("shell", "rm", "-f", "$dir/$n")) | Out-Null }
    Write-Host "deleted $($names.Count) profile(s) on the device (copies in $local)"
}
