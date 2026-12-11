#pragma once
// Which file of a GitHub release this build downloads (update.cpp; tested by
// tools/update_asset_test). Every disc release has a build of its own, and all of them are
// uploaded to the same GitHub release:
//   Windows: RedThree-windows-x64.zip (USA), RedThree-GLRP64-WindowsPC.zip (Europe), GLRF64
//            (France), GLRD64 (Germany), GWXJ13 (Japan)
//   Linux:   RedThree-x86_64.AppImage (USA), RedThree-GLRP64-linux.AppImage, ...
//   Android: RedThree-GLRE64-android-arm64.apk (every release with its disc ID, USA too; the
//            emulator's builds -android-x86_64.apk)
// (tools/make_release_win.ps1, tools/make_appimage.sh and tools/build_android.ps1 write these names.)
// An APK's name ends in ".apk": neither updater of Windows or Linux can take it (they want their
// exact name, 0.3.1's a "-windows-x64.zip" or "-x86_64.AppImage" end), nor RecompLauncher (no
// Windows or Linux file kind; it sets ".apk" aside as another platform's).
// The USA names are the ones the updater of 0.3.1 and before, already in players' hands, looks
// for: it takes the LAST asset whose name ends in "-windows-x64.zip" (Windows) or
// "-x86_64.AppImage" (Linux). The other releases' names must never end that way, or a USA copy
// of 0.3.1 could install a build that does not accept its disc.
// They also avoid the words RecompLauncher reads as a system or a processor ("windows", "win",
// "win64", "pc", "x64", "x86_64", "amd64", ...; "WindowsPC" is one word to it). Without a name
// pattern in its catalog, it scores each file by those words and, on an update, takes the file
// whose name shares the most words with the one installed (ties: the first by name). Names like
// "RedThree-windows-x64-GLRP64.zip" score as high as the USA zip and share all its words, and
// "-GLRD64" sorts before ".zip": a USA copy installed by the launcher would update to the German
// build. With these names the USA file is the only best-scoring one.
// This updater takes its own file by its exact name and nothing else: when the release has no
// file for this build, there is no update to install (the menu points to the release page).
// No dependencies beyond the standard library, so the test builds it on its own.
#include <string>
#include <vector>

namespace rt::update::asset {

enum class Platform { Windows, Linux };

// The file name of this build's download: base "RedThree" (the app's name without spaces), the
// disc ID ("GLRP64"; ignored for the USA release, whose names are the ones 0.3.1 looks for).
inline std::string nameFor(const std::string& base, const std::string& discId, bool usa, Platform p) {
    if (p == Platform::Windows) return usa ? base + "-windows-x64.zip" : base + "-" + discId + "-WindowsPC.zip";
    return usa ? base + "-x86_64.AppImage" : base + "-" + discId + "-linux.AppImage";
}

// Android's APK of a release: "RedThree-GLRP64-android-arm64.apk" (abi: "arm64" or "x86_64", as
// tools/build_android.ps1 names it). The app does not install it itself (update.cpp): the menu
// says which file on the release page is this app's.
inline std::string apkNameFor(const std::string& base, const std::string& discId, const std::string& abi) {
    return base + "-" + discId + "-android-" + abi + ".apk";
}

// The index in `names` of the one that is exactly `wanted`, or -1: never another release's file.
inline int pick(const std::vector<std::string>& names, const std::string& wanted) {
    for (size_t i = 0; i < names.size(); i++)
        if (names[i] == wanted) return int(i);
    return -1;
}

// What the updater makes of a release (update.cpp's check; the test runs it for every build over
// releases with all, some or none of the builds' files): this build's file (by its exact name),
// and whether it can be installed. `installable`: this copy can replace itself (a release
// download); `sums`: the release has SHA256SUMS.txt. The same rule for every disc release.
struct Choice {
    int own = -1;          // the index of this build's file in the release, or -1: none for it
    bool install = false;  // its file and a checksum list are there, and this copy can take them
    bool noAsset = false;  // this copy could, but the release has no file for this build: the page
    bool noSums = false;   // this copy could, its file is there, but no SHA256SUMS.txt: the page
};
inline Choice choose(const std::vector<std::string>& names, const std::string& wanted, bool installable, bool sums) {
    Choice c;
    c.own = pick(names, wanted);
    c.install = installable && c.own >= 0 && sums;
    c.noAsset = installable && c.own < 0;
    c.noSums = installable && c.own >= 0 && !sums;
    return c;
}

// The checksum of `asset` in a SHA256SUMS.txt (sha256sum's "<64 hex>  <name>", or " *<name>"
// for binary mode; CRLF or LF), or "" when no line names exactly that file.
inline std::string checksumFor(const std::string& sums, const std::string& asset) {
    std::string found;
    size_t pos = 0;
    while (pos < sums.size()) {
        size_t end = sums.find('\n', pos);
        if (end == std::string::npos) end = sums.size();
        std::string line = sums.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() < 66 || line[64] != ' ') continue;
        std::string name = line.substr(65);
        if (!name.empty() && (name[0] == ' ' || name[0] == '*')) name.erase(0, 1);
        if (name == asset) found = line.substr(0, 64);
    }
    return found;
}

}  // namespace rt::update::asset
