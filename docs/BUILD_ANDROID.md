# Building Red Three for Android (experimental)

Android isn't supported yet. The port came over from Red Two\*, where it was started and then
shelved, and it hasn't been run with Red Three. Expect it to build; don't expect it to run at
full speed, or at all, on every phone.

To play it you need a phone or tablet with a 64-bit ARM processor, Android 10 or newer and
Vulkan 1.1, and your own Rebel Strike disc image. The APK is built on a Windows PC.

## 1. Install the tools (Windows PC)

Everything the normal Windows build needs (see README: Visual Studio 2022 Build Tools with C++
and its Clang tools, CMake, Ninja, Python 3, Git), and:

| What | Package | Download | On disk |
|---|---|---|---|
| Android SDK command-line tools | [commandlinetools-win](https://developer.android.com/studio#command-line-tools-only) | ~150 MB | ~300 MB |
| NDK r27d (or newer) | `ndk;27.3.13750724` | ~780 MB | ~2.5 GB |
| SDK build tools | `build-tools;35.0.0` | ~60 MB | ~150 MB |
| Android 15 platform | `platforms;android-35` | ~65 MB | ~120 MB |
| CMake 3.25 or newer, with Ninja | `cmake;3.31.1` | ~30 MB | ~80 MB |
| JDK 17 or newer | e.g. Microsoft Build of OpenJDK 17 or Temurin 17 | ~190 MB | ~320 MB |

About 1.3 GB to download and 3.5 GB installed; the build folder takes several GB more (like the
Windows build's). Android Studio (about 1.2 GB more) includes the SDK manager and a JDK, if you
prefer a window to the command line.

With the command-line tools unpacked as `%LOCALAPPDATA%\Android\Sdk\cmdline-tools\latest`:

```
cd %LOCALAPPDATA%\Android\Sdk\cmdline-tools\latest\bin
sdkmanager --licenses
sdkmanager "ndk;27.3.13750724" "build-tools;35.0.0" "platforms;android-35" "cmake;3.31.1" "platform-tools"
```

(The SDK manager's usual CMake, 3.22.1, is too old; the build script then uses the CMake on
PATH instead.) If the SDK isn't in `%LOCALAPPDATA%\Android\Sdk`, set `ANDROID_HOME` to where it
is. Set `JAVA_HOME` to the JDK unless Android Studio is installed.

## 2. Build the Windows version first

The game's code is translated on the PC, so the Android build needs the PC's recompiler,
`r2recomp.exe`. Any Windows build makes it (README, Building, steps 1 to 3), including the
extracted `rescode` folder, which the Android build needs too.

## 3. Build the APK

USA disc (`GLRE64`):

```
powershell -ExecutionPolicy Bypass -File tools\build_android.ps1 -Disc "<path to your disc image>" -ExtraCode "<full path to rescode>"
```

The first build takes a long time. The result is `build\RedThree-GLRE64-android-arm64.apk`.

Each release is its own app. For another one, add `-Game GLRP64` (or `GLRF64`, `GLRD64`,
`GWXJ13`) and use that disc; the `rescode` folder is the same for all five discs
(docs/REGIONS.md). Its app ID gets the disc ID added
(`io.github.typingturtle.redthree.glrp64`) and its name says which it is (Red Three EU), so
releases install side by side, each with its own settings and saves.

The version name comes from `VERSION` and the version code from it (0.3.2: 30200), so a newer
release installs over an older one.

The first run creates a signing key, `%USERPROFILE%\.android\redthree-release.jks`, with its
password in `redthree-release.password.txt` next to it. Keep both: Android installs an update
only when it's signed with the same key.

## 4. Install it

Copy the APK to the device and open it (allow installs from that app when Android asks), or
with USB debugging on: `adb install -r build\RedThree-GLRE64-android-arm64.apk`.

Copy your disc image to the device too. The app asks for it on the first start (the system's
file picker: any folder, an SD card or a USB stick).

Settings, saves and logs are in `Android/data/<app ID>/files` on the device's storage.

Updates: the app asks GitHub for a newer release at start (menu: **Check for updates**) and, if
there is one, names its APK (`RedThree-<disc ID>-android-arm64.apk`) and opens the release page.
It does not install anything itself: open the downloaded APK to install it over the app (signed
with the same key, settings and saves stay).

## Trying it without a phone (Android Emulator)

The Android Emulator on a Windows PC can run Red Three built for x86-64:

```
powershell -ExecutionPolicy Bypass -File tools\build_android.ps1 -Abi x86_64 -Disc "<path to your disc image>" -ExtraCode "<full path to rescode>"
```

There is no prebuilt Dawn (the graphics layer) for that, so the first build also builds Dawn
from source: much longer, and it needs Git and Python. Then install the emulator and an
x86-64 system image (`sdkmanager "emulator" "system-images;android-35;google_apis;x86_64"`,
about 1.8 GB, several GB more for the virtual device), create a device with
`avdmanager create avd -n rs -k "system-images;android-35;google_apis;x86_64"`, start it with
`emulator -avd rs -gpu host`, and `adb install` the APK.

This checks that the app starts, finds the disc and draws. Its speed says nothing about a phone.
The emulator can also run the ARM APK (Android 11 and newer x86-64 images translate ARM code),
but slower still, and the translation may not cope with Red Three's fixed memory addresses and
fault handling.

## PGO (profile-guided optimization)

Off unless asked for. Android builds use their own profiles: the Windows release's are made
with LLVM 19, which the NDK's clang (r27: clang 18) cannot read.

1. Build the instrumented app (its own build folder and APK, `...-pgogen.apk`; the same app ID):

   ```
   powershell -ExecutionPolicy Bypass -File tools\build_android.ps1 -PgoGen -Abi x86_64 -Disc "<disc image>" -ExtraCode "<full path to rescode>"
   ```

2. Install it (`adb install -r build\RedThree-GLRE64-android-x86_64-pgogen.apk`) and play. It
   writes `red_three-<pid>.profraw` into `Android/data/<app ID>/files` every 30 seconds
   (`-Env "R2_PGO_WRITE_SECS=10"` for more often). Play what the Windows profile is trained on:
   Hoth and the Trials, into gameplay. Several runs add up.
3. Pull and merge them with the NDK's `llvm-profdata`:

   ```
   powershell -ExecutionPolicy Bypass -File tools\pgo_android.ps1 -Game GLRE64 -Clear
   ```

   This writes `pgo\android\red_three.profdata` (Europe, France and Germany:
   `red_three_eu.profdata` with `-Game GLRP64`; Japan: `red_three_jp.profdata`).
4. Build with it: `-PgoUse auto` (or `-PgoUse <file>`). The build then prints how many
   functions the profile covered, for the generated game code and for the runtime, and writes
   the files that were not fully covered to `<build folder>\pgo_report.txt`.

A profile trained on the emulator (x86-64) can be used for the phone build (arm64): the game's
generated code is the same on both, so it should match almost entirely; runtime code that
differs by processor is compiled without the profile, and the report counts it as out of date.
A profile trained on a phone can be saved as `pgo\android\red_three-arm64.profdata`
(`-Out`), which `-PgoUse auto` prefers for arm64 builds. Make new profiles for each release,
as on Windows.

## Known limits

- Save states load only in the session that made them.
- Touch controls are there (shown after the screen is touched); a controller is better.
- Slower phones will not hold full speed.
- The graphics thread (`R2_PERF_GPTHREAD=3`, on by default on Windows) is off by default on
  Android until a test on an arm64 phone passes: it has not run on Android yet. Testers turn it
  on with the menu's **Graphics thread** row (in the launcher it applies to that start; in the
  game, after the app is closed and started again) or `gp_thread=3` in `settings.ini` (remove the
  line for the default). The log says which mode runs and why: the line starting `graphics
  thread: mode`. If the picture breaks or the game stops responding, turn it off and report it
  with the log.
- Devices whose kernel gives apps a 36-bit address space (64 GiB; some with 16 KiB pages) stop at
  startup: the game's memory has to sit at a fixed address (128 GiB) and cannot be reserved
  there (the log says "guest memory could not be reserved").

## Reporting problems

Open an issue with the device model, Android version, and what happened. A log helps:
`adb logcat -d > log.txt` right after the problem (Red Three's lines are tagged `RedThree`).

---

\* Red Two's Android port (`android/`, `tools/build_android.ps1`, `android/compat/`), by Red
Two's authors (MIT); see Credit in the README.
