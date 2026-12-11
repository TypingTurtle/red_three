// Which file of a GitHub release each build's updater downloads (src/runtime/update_asset.h).
// Checks, for the 0.3.2 release's asset list (one download per disc release, all in one GitHub
// release):
// - each of the five builds (USA, Europe, France, Germany, Japan), Windows and Linux, picks its
//   own file and nothing else (ua::pick, which update.cpp calls), in many upload orders;
// - a list without a build's own file gives no file (never another release's);
// - every build's whole check (ua::choose: install, no file, no checksum list) over releases with
//   every mix of the builds' files, in several orders, and the checksum line it then needs;
// - the updater of 0.3.1 (already in players' hands), copied verbatim: its asset choice (the LAST
//   asset whose name ends in "-windows-x64.zip" / "-x86_64.AppImage") picks the USA file, and its
//   SHA256SUMS.txt matcher finds the USA line among every other release's lines;
// - SHA256SUMS.txt lines are matched by the exact file name (ua::checksumFor);
// - a MODEL of RecompLauncher's choice (third-party, see the rl namespace below): a USA copy that
//   the launcher installed, on Windows or Linux, updates to the USA file, and a first install
//   suggests the USA file.
// Prints one line per check (a check over many orders prints once); exits 1 on a failed check.
// Usage: tools/update_asset_test/run.sh
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "update_asset.h"

namespace ua = rt::update::asset;
using Names = std::vector<std::string>;

static int s_failed = 0, s_checks = 0;
static void check(bool ok, const std::string& what, const std::string& got) {
    printf("%s  %-84s %s\n", ok ? "ok  " : "FAIL", what.c_str(), got.c_str());
    s_checks++;
    if (!ok) s_failed++;
}

struct Build {
    const char* id;
    bool usa;
};
static const Build kBuilds[] = {{"GLRE64", true}, {"GLRP64", false}, {"GLRF64", false}, {"GLRD64", false}, {"GWXJ13", false}};

static bool contains(const Names& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

// --- The updater of 0.3.1, VERBATIM ------------------------------------------------------------
// origin/release-0.3.1.1 src/runtime/update.cpp (the same file on v0.2 ... v0.3.1.1): endsWith
// (:111-114), the asset loop in checkWorker (:444-458; only the JSON access is replaced by a list
// of names) and the SHA256SUMS.txt matcher in installWorker (:507-519; sums.body -> body).
namespace v031 {
bool endsWith(const std::string& s, const char* suffix) {
    const size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}
std::string pickAsset(const Names& assets, bool win32) {
    std::string asset;
    const char* suffix = win32 ? "-windows-x64.zip" : "-x86_64.AppImage";
    for (const std::string& name : assets) {
        if (endsWith(name, suffix)) {
            asset = name;
        }
    }
    return asset;
}
std::string checksum(const std::string& body, const std::string& asset) {
    std::string expected;
    {
        size_t pos = 0;
        while (pos < body.size()) {
            size_t end = body.find('\n', pos);
            if (end == std::string::npos) end = body.size();
            std::string line = body.substr(pos, end - pos);
            pos = end + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            const size_t sp = line.find(' ');
            if (sp == 64 && endsWith(line, asset.c_str()) && (line.size() == 64 + 2 + asset.size() || line.size() == 64 + 1 + asset.size()))
                expected = line.substr(0, 64);
        }
    }
    return expected;
}
}  // namespace v031

// --- RecompLauncher: a MODEL of third-party code, traced by hand ----------------------------------
// NOT RecompLauncher itself, and not run against it: a C++ re-expression of its asset choice as
// read in github.com/elripalda/RecompLauncher at commit 41bdc987a50cb777bb03871e9fbd3310aec7c0ea
// (Dec 10 2026): src-tauri/src/assets.rs (words, OS_WORDS, score, pick, choices, all_for, says_os,
// describe, most_like, wild, matching) and src-tauri/src/lib.rs `install` (~555-590: the silent
// pick, the update by most_like, the first-install question). If the launcher changes, this model
// says nothing about the new version. Left out: the Linux+Proton first install that lists both
// systems' files (lib.rs ~530), copies of one file under two names (every Red Three file is a
// different build), the Android list (decided on the launcher's site), the catalog's release
// choice (tag / pre-release). Red Three's catalog entry (its name patterns) was not readable, so
// every check runs with several patterns, none included.
namespace rl {
const int kMin = -2147483647 - 1;
Names words(const std::string& name) {
    std::string n = name;
    for (char& c : n) c = char(tolower((unsigned char)c));
    for (const char* from : {"x86_64", "x86-64"})
        for (size_t p; (p = n.find(from)) != std::string::npos;) n.replace(p, 6, "x64");
    Names out;
    std::string w;
    for (char c : n) {
        if (isalnum((unsigned char)c) && (unsigned char)c < 128) w += c;
        else if (!w.empty()) out.push_back(w), w.clear();
    }
    if (!w.empty()) out.push_back(w);
    return out;
}
std::string lower(std::string s) {
    for (char& c : s) c = char(tolower((unsigned char)c));
    return s;
}
bool has(const Names& w, std::initializer_list<const char*> list) {
    for (const std::string& x : w)
        for (const char* l : list)
            if (x == l) return true;
    return false;
}
const std::vector<std::pair<std::string, Names>> kOsWords = {
    {"windows", {"windows", "win", "win64", "win32", "win10", "msvc", "pc"}},
    {"linux", {"linux", "appimage", "ubuntu", "debian", "steamdeck", "deck", "x86_64"}},
    {"macos", {"macos", "mac", "osx", "darwin", "apple", "dmg", "universal"}},
};
bool hasAny(const Names& w, const Names& list) {
    for (const std::string& x : w)
        if (contains(list, x)) return true;
    return false;
}
bool endsWithCi(const std::string& name, const std::string& end) {
    const std::string n = lower(name);
    return n.size() >= end.size() && n.compare(n.size() - end.size(), end.size(), end) == 0;
}
std::string kind(const std::string& name) {
    static const std::pair<const char*, const char*> ends[] = {
        {".tar.gz", "tar.gz"}, {".tgz", "tar.gz"}, {".tar.xz", "tar.xz"}, {".txz", "tar.xz"}, {".tar.zst", "tar.zst"},
        {".tzst", "tar.zst"}, {".zip", "zip"}, {".7z", "7z"}, {".rar", "rar"}, {".appimage", "appimage"},
        {".exe", "exe"}, {".msi", "msi"}, {".dmg", "dmg"}};
    for (const auto& [e, k] : ends)
        if (endsWithCi(name, e)) return k;
    return "";
}
bool usable(const std::string& os, const std::string& k) {
    if (os == "windows") return k == "zip" || k == "7z" || k == "rar" || k == "exe" || k == "msi";
    if (os == "linux") return k == "appimage" || k == "tar.gz" || k == "tar.xz" || k == "tar.zst" || k == "zip" || k == "7z" || k == "rar";
    return false;
}
bool usableFile(const std::string& os, const std::string& name) {
    const std::string k = kind(name);
    if (!k.empty() && usable(os, k)) return true;
    if ((k == "tar.gz" || k == "tar.xz" || k == "tar.zst") && os == "windows") return has(words(name), {"windows", "win", "win64", "win32"});
    return false;
}
bool dependency(const std::string& n, const Names& w) {
    for (const char* p : {"llvm-mingw", "mingw-w64", "msys2-", "w64devkit", "vulkansdk", "vulkan-sdk", "fidelityfx-sdk", "dxsdk", "winlibs-", "clang+llvm-"})
        if (n.rfind(p, 0) == 0) return true;
    for (const char* p : {"llvm-", "cmake-"})
        if (n.rfind(p, 0) == 0 && n.size() > strlen(p) && isdigit((unsigned char)n[strlen(p)])) return true;
    if (n.rfind("ninja-", 0) == 0)
        for (const char* s : {"linux", "win", "mac"})
            if (n.compare(6, strlen(s), s) == 0) return true;
    return has(w, {"devel", "toolchain", "toolchains"});
}
bool notABuild(const std::string& name) {
    const Names w = words(name);
    const std::string n = lower(name);
    for (const char* e : {".sha256", ".sig", ".asc", ".pdb"})
        if (endsWithCi(n, e)) return true;
    return has(w, {"symbols", "pdb", "debug", "dbg", "source", "sources", "src"}) || dependency(n, w);
}
const Names kToolWords = {"config", "configure", "settings", "setting", "options", "xlate", "translate", "translator", "shader", "shaders",
                          "compiler", "compile", "deps", "patcher", "patch", "extractor", "extract", "converter", "convert", "dumper",
                          "packer", "unpacker", "server", "dedicated", "benchmark", "configurator", "devtool", "bktr", "keygen"};
bool toolBuild(const std::string& name, const Names& assets) {
    std::vector<Names> builds;
    for (const std::string& a : assets)
        if (!kind(a).empty() && !notABuild(a)) builds.push_back(words(a));
    for (const std::string& w : words(name)) {
        if (!contains(kToolWords, w)) continue;
        bool shared = true;
        for (const Names& b : builds) shared = shared && contains(b, w);
        if (!shared) return true;
    }
    return false;
}
Names guessable(const Names& assets) {
    Names out;
    for (const std::string& a : assets)
        if (!toolBuild(a, assets)) out.push_back(a);
    return out;
}
bool forOtherPlatform(const std::string& name) {
    const std::string n = lower(name);
    for (const char* e : {".apk", ".ipa", ".nsp", ".xci", ".nro", ".vpk", ".pkg"})
        if (endsWithCi(n, e)) return true;
    static const std::regex version(R"((?:^|[^a-z0-9])v?\d+(?:\.\d+)+|(?:^|[^a-z0-9])v\d+)");
    std::smatch m;
    if (!std::regex_search(n, m, version)) return false;
    return has(words(n.substr(size_t(m.position(0) + m.length(0)))),
               {"switch", "switch2", "nx", "nsp", "xci", "nro", "android", "apk", "aab", "ios", "ipa", "ps4", "ps5", "vita", "psp",
                "3ds", "wiiu", "wii", "xbox", "vpk"});
}
bool otherArch(const std::string& name, const std::string& arch) {
    const Names w = words(name);
    if (has(w, {"armhf", "armhfp", "armel", "armv6", "armv7", "armv7l", "armv7hl"})) return true;
    const bool arm = has(w, {"arm64", "aarch64", "arm"}), x64 = has(w, {"x64", "x86_64", "amd64", "win64", "64bit"});
    return arch == "arm64" ? x64 && !arm : arm && !x64;
}
bool otherOs(const std::string& name, const std::string& os) {
    const Names w = words(name);
    bool other = false, mine = false;
    for (const auto& [o, list] : kOsWords)
        for (const std::string& x : w)
            if (contains(list, x)) {
                if (o != os && !(o == "linux" && x == "x86_64")) other = true;
                if (o == os) mine = true;
            }
    return other && !mine;
}
int score(const std::string& name, const std::string& os, const std::string& arch) {
    if (!usableFile(os, name)) return kMin;
    const std::string k = kind(name);
    if (notABuild(name) || otherArch(name, arch) || otherOs(name, os) || forOtherPlatform(name)) return kMin;
    const Names w = words(name);
    int s = 0;
    for (const auto& [o, list] : kOsWords)
        if (o == os && hasAny(w, list)) s += 50;
    if (arch == "arm64" ? has(w, {"arm64", "aarch64", "arm"}) : has(w, {"x64", "x86_64", "amd64", "win64", "64bit"})) s += 20;
    if (has(w, {"flatpak"})) s -= 40;
    if (has(w, {"setup", "installer", "install"})) s -= 15;
    if (has(w, {"playtest"})) s -= 5;
    if (os == "windows" && k == "zip") s += 12;
    else if (os == "windows" && k == "7z") s += 10;
    else if (os == "windows" && k == "exe") s += 6;
    else if (os == "windows" && k == "msi") s += 2;
    else if (os == "linux" && k == "appimage") s += 14;
    else if (os == "linux" && (k == "tar.gz" || k == "tar.xz" || k == "tar.zst")) s += 12;
    else if (os == "linux" && k == "zip") s += 8;
    else s += 4;
    if (has(w, {"server", "dedicated", "srv", "editor", "tools", "toolkit", "sdk", "modkit", "devkit"})) s -= 60;
    return s + 1000;
}
bool wild(const std::string& pattern, const std::string& name) {
    const std::string p = lower(pattern), n = lower(name);
    size_t pi = 0, ni = 0, mark = 0;
    long star = -1;
    while (ni < n.size()) {
        if (pi < p.size() && (p[pi] == '?' || p[pi] == n[ni])) pi++, ni++;
        else if (pi < p.size() && p[pi] == '*') star = long(pi), mark = ni, pi++;
        else if (star >= 0) pi = size_t(star) + 1, mark++, ni = mark;
        else return false;
    }
    while (pi < p.size() && p[pi] == '*') pi++;
    return pi == p.size();
}
std::string seps(std::string s) {
    for (char& c : s)
        if (c == '.' || c == '_' || c == ' ') c = '-';
    return s;
}
bool sameShape(const std::string& a, const std::string& b) {
    auto parts = [](const std::string& s) {
        std::vector<std::pair<bool, std::string>> v;
        for (char c : lower(s)) {
            const bool d = isdigit((unsigned char)c);
            if (!v.empty() && v.back().first == d) v.back().second += c;
            else v.push_back({d, std::string(1, c)});
        }
        return v;
    };
    const auto x = parts(a), y = parts(b);
    if (x.size() != y.size()) return false;
    for (size_t i = 0; i < x.size(); i++)
        if (x[i].first != y[i].first || (!x[i].first && x[i].second != y[i].second)) return false;
    return true;
}
Names matching(const Names& assets, const std::string& p) {
    Names exact, loose, shape;
    for (const std::string& a : assets)
        if (wild(p, a)) exact.push_back(a);
    if (!exact.empty()) return exact;
    for (const std::string& a : assets)
        if (wild(seps(p), seps(a))) loose.push_back(a);
    const bool digit = std::any_of(p.begin(), p.end(), [](char c) { return isdigit((unsigned char)c); });
    if (!loose.empty() || p.find_first_of("*?") != std::string::npos || !digit) return loose;
    for (const std::string& a : assets)
        if (sameShape(p, a)) shape.push_back(a);
    return shape;
}
Names named(const Names& assets, const std::string& p) {
    const Names all = matching(assets, p);
    Names games;
    for (const std::string& a : all)
        if (!toolBuild(a, assets)) games.push_back(a);
    return games.empty() ? all : games;
}
Names pool(const Names& assets, const std::string& arch, const std::string& pattern) {
    if (pattern.find_first_not_of(" \t") == std::string::npos) return guessable(assets);
    const Names n = named(assets, pattern);
    const bool onlyOtherArch = !n.empty() && std::all_of(n.begin(), n.end(), [&](const std::string& a) { return otherArch(a, arch); });
    return onlyOtherArch ? guessable(assets) : n;
}
// best_by: the best-scoring file, the LAST of equals
std::string bestBy(const Names& list, const std::function<int(const std::string&)>& key) {
    if (list.empty()) return "";
    int top = kMin;
    for (const std::string& a : list) top = std::max(top, key(a));
    std::string last;
    for (const std::string& a : list)
        if (key(a) == top) last = a;
    return last;
}
std::string pick(const Names& assets, const std::string& os, const std::string& arch, const std::string& pattern) {
    if (pattern.find_first_not_of(" \t") != std::string::npos) {
        const Names n = named(assets, pattern);
        Names use;
        for (const std::string& a : n)
            if (!otherArch(a, arch) && !notABuild(a) && !forOtherPlatform(a) && usableFile(os, a)) use.push_back(a);
        const std::string best = bestBy(use, [&](const std::string& a) { return std::max(score(a, os, arch), 0); });
        if (!best.empty()) return best;
        if (n.empty()) return "";
    }
    Names builds;
    for (const std::string& a : guessable(assets))
        if (score(a, os, arch) > 0) builds.push_back(a);
    return bestBy(builds, [&](const std::string& a) { return score(a, os, arch); });
}
Names choices(const Names& assets, const std::string& os, const std::string& arch, const std::string& pattern) {
    const Names p = pool(assets, arch, pattern);
    int best = kMin;
    for (const std::string& a : p) best = std::max(best, score(a, os, arch));
    Names out;
    if (best <= 0) return out;
    for (const std::string& a : p)
        if (score(a, os, arch) == best) out.push_back(a);
    return out;
}
bool saysOs(const std::string& name, const std::string& os) {
    const std::string k = kind(name);
    if ((os == "windows" && k == "exe") || (os == "linux" && k == "appimage") || (os == "macos" && k == "dmg")) return true;
    for (const auto& [o, list] : kOsWords)
        if (o == os && hasAny(words(name), list)) return true;
    return false;
}
Names allFor(const Names& assets, const std::string& os, const std::string& arch, const std::string& pattern) {
    std::vector<std::pair<int, std::string>> v;
    for (const std::string& a : pool(assets, arch, pattern))
        if (score(a, os, arch) != kMin) v.push_back({score(a, os, arch), a});
    auto keepIf = [&](const std::function<bool(const std::string&)>& f) {
        if (std::any_of(v.begin(), v.end(), [&](const auto& x) { return !f(x.second); }))
            v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& x) { return f(x.second); }), v.end());
    };
    keepIf([](const std::string& a) { return has(words(a), {"server", "dedicated", "srv"}); });
    keepIf([](const std::string& a) {
        const Names w = words(a);
        for (size_t i = 0; i + 1 < w.size(); i++)
            if (w[i] == "save" && w[i + 1] == "editor") return true;
        return false;
    });
    keepIf([](const std::string& a) { return endsWithCi(a, ".msi"); });
    keepIf([](const std::string& a) { return endsWithCi(a, ".dmg"); });
    if (std::any_of(v.begin(), v.end(), [&](const auto& x) { return saysOs(x.second, os); }))
        v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& x) { return !saysOs(x.second, os); }), v.end());
    std::stable_sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first != y.first ? x.first > y.first : x.second < y.second; });
    Names out;
    for (const auto& x : v) out.push_back(x.second);
    return out;
}
std::string describe(const std::string& name, const std::string& os) {
    const Names w = words(name);
    const bool bit32 = has(w, {"x86", "i386", "i686", "win32", "32bit"}) && !has(w, {"x64", "x86_64", "amd64", "win64", "64bit"});
    const std::string k = kind(name);
    if (has(w, {"flatpak"})) return "Flatpak";
    if (os == "linux" && k == "appimage") return "AppImage";
    if (os == "linux") return "Linux Folder";
    if (os == "windows" && k == "msi") return "Installer";
    if (os == "windows" && k == "exe") return has(w, {"setup", "installer", "install"}) ? (bit32 ? "32-Bit Installer" : "Installer") : (bit32 ? "32-Bit Program" : "Program");
    if (os == "windows") return bit32 ? "32-Bit Portable" : "Portable";
    return "Build";
}
// most_like: of equally close names, the FIRST in the list (lists come best first, then by name)
std::string mostLike(const Names& list, const std::string& before) {
    const Names had = words(before);
    std::string best;
    int bestN = -1;
    for (const std::string& a : list) {
        int n = 0;
        for (const std::string& w : words(a))
            if (contains(had, w) && !std::all_of(w.begin(), w.end(), [](char c) { return isdigit((unsigned char)c) || c == '.'; })) n++;
        if (n > bestN) best = a, bestN = n;
    }
    return best;
}
struct Outcome {
    enum Kind { None, Silent, Update, Ask } kind = None;
    std::string file;  // Silent / Update: the file installed; Ask: the suggested one (marked *)
    Names offered;     // Ask: every file in the question
};
// lib.rs `install` (~555-590), no file chosen by the player; `had` = the installed file's name or "".
Outcome install(const Names& assets, const std::string& os, const std::string& pattern, const std::string& had) {
    const std::string arch = "x64";
    Outcome o;
    o.file = pick(assets, os, arch, pattern);
    if (o.file.empty()) return o;
    const Names ch = choices(assets, os, arch, pattern), all = allFor(assets, os, arch, pattern);
    std::set<std::string> forms;
    for (const std::string& a : all) {
        std::string d = lower(describe(a, os));
        if (d.rfind("32-bit ", 0) == 0) d.erase(0, 7);
        forms.insert(d);
    }
    const bool several = ch.size() > 1 || forms.size() > 1;
    if (!had.empty() && several) {
        Names same;
        for (const std::string& a : all)
            if (describe(a, os) == describe(had, os)) same.push_back(a);
        const std::string m = mostLike(same.empty() ? all : same, had);
        if (!m.empty()) o.file = m;
        o.kind = Outcome::Update;
        return o;
    }
    if (had.empty() && several) {
        o.kind = Outcome::Ask;
        o.offered.push_back(o.file);
        for (const std::string& a : all)
            if (a != o.file) o.offered.push_back(a);
        return o;
    }
    o.kind = had.empty() ? Outcome::Silent : Outcome::Update;
    return o;
}
}  // namespace rl

static std::string join(const Names& v) {
    std::string s;
    for (const std::string& x : v) s += (s.empty() ? "" : " ") + x;
    return s;
}

int main() {
    // --- The names the packers write (tools/make_release_win.ps1, tools/make_appimage.sh) ---------
    const Names expectWin = {"RedThree-windows-x64.zip", "RedThree-GLRP64-WindowsPC.zip", "RedThree-GLRF64-WindowsPC.zip",
                             "RedThree-GLRD64-WindowsPC.zip", "RedThree-GWXJ13-WindowsPC.zip"};
    const Names expectLinux = {"RedThree-x86_64.AppImage", "RedThree-GLRP64-linux.AppImage", "RedThree-GLRF64-linux.AppImage",
                               "RedThree-GLRD64-linux.AppImage", "RedThree-GWXJ13-linux.AppImage"};
    for (size_t b = 0; b < 5; b++) {
        check(ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, ua::Platform::Windows) == expectWin[b],
              std::string("name: ") + kBuilds[b].id + " Windows", expectWin[b]);
        check(ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, ua::Platform::Linux) == expectLinux[b],
              std::string("name: ") + kBuilds[b].id + " Linux", expectLinux[b]);
    }

    // --- The 0.3.2 main release (notes/updater_regions.md, "upload rules"), the optional files in --
    // (regional AppImages, Android APKs: tools/build_android.ps1's names, phones' and the emulator's)
    Names mainRelease = {"RedThree-windows-x64.zip", "RedThree-x86_64.AppImage", "RedThree-linux-x64.zip", "SHA256SUMS.txt"};
    for (size_t b = 1; b < 5; b++) mainRelease.push_back(expectWin[b]);
    Names withAppImages = mainRelease;
    for (size_t b = 1; b < 5; b++) withAppImages.push_back(expectLinux[b]);
    Names everything = withAppImages;
    for (const Build& b : kBuilds) {
        everything.push_back(std::string("RedThree-") + b.id + "-android-arm64.apk");
        everything.push_back(std::string("RedThree-") + b.id + "-android-x86_64.apk");
    }
    // The Experimental zips belong in a separate pre-release; the in-app updaters are checked with
    // them in the same release too (the worst case for them)
    const Names experimental = {"RedThree-ExperimentalVR-win64.zip", "RedThree-ExperimentalVR-GLRP64-win64.zip",
                                "RedThree-ExperimentalVR-GLRF64-win64.zip", "RedThree-ExperimentalVR-GLRD64-win64.zip",
                                "RedThree-ExperimentalVR-GWXJ13-win64.zip"};
    Names worst = everything;
    worst.insert(worst.end(), experimental.begin(), experimental.end());

    std::mt19937 rng(1234);
    const int kOrders = 400;
    // order 0 = as listed, 1 = reversed, the rest shuffled
    auto ordered = [&](Names list, int k) {
        if (k == 1) std::reverse(list.begin(), list.end());
        if (k >= 2) std::shuffle(list.begin(), list.end(), rng);
        return list;
    };

    // --- 0.3.2's updater (ua::pick, as update.cpp calls it) and 0.3.1's, every order ---------------
    {
        int bad032 = 0, bad031 = 0;
        std::string sample;
        for (int k = 0; k < kOrders; k++) {
            const Names list = ordered(worst, k);
            for (size_t b = 0; b < 5; b++)
                for (ua::Platform p : {ua::Platform::Windows, ua::Platform::Linux}) {
                    const std::string want = p == ua::Platform::Windows ? expectWin[b] : expectLinux[b];
                    const int i = ua::pick(list, ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, p));
                    if (i < 0 || list[size_t(i)] != want) bad032++, sample = want;
                }
            if (v031::pickAsset(list, true) != "RedThree-windows-x64.zip" || v031::pickAsset(list, false) != "RedThree-x86_64.AppImage")
                bad031++;
        }
        check(bad032 == 0, "0.3.2 updater: each of 5 builds x 2 systems takes its own file, " + std::to_string(kOrders) + " orders",
              bad032 ? sample : std::to_string(worst.size()) + " files");
        check(bad031 == 0, "0.3.1 updater (verbatim): USA zip / USA AppImage, " + std::to_string(kOrders) + " orders",
              std::to_string(bad031) + " wrong");
    }

    // Own file missing: no file, for each build in turn (every other release's file present)
    for (size_t b = 0; b < 5; b++)
        for (ua::Platform p : {ua::Platform::Windows, ua::Platform::Linux}) {
            const std::string own = ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, p);
            Names list;
            for (const std::string& n : worst)
                if (n != own) list.push_back(n);
            std::shuffle(list.begin(), list.end(), rng);
            const int i = ua::pick(list, own);
            check(i < 0, std::string("own file missing: ") + kBuilds[b].id + (p == ua::Platform::Windows ? " Windows" : " Linux"),
                  i < 0 ? "(none)" : list[size_t(i)]);
        }
    // Android (update.cpp: the check names this app's APK, never installs): each of the five
    // releases, both processors, finds its own APK and nothing else, and none when it is missing;
    // no Windows or Linux build's name is an APK's
    {
        int bad = 0;
        std::string sample;
        for (size_t b = 0; b < 5; b++)
            for (const char* abi : {"arm64", "x86_64"}) {
                const std::string want = ua::apkNameFor("RedThree", kBuilds[b].id, abi);
                if (want != std::string("RedThree-") + kBuilds[b].id + "-android-" + abi + ".apk") bad++, sample = want;
                for (int k = 0; k < kOrders; k++) {
                    const Names list = ordered(worst, k);
                    const int i = ua::pick(list, want);
                    if (i < 0 || list[size_t(i)] != want) bad++, sample = want;
                }
                Names without;
                for (const std::string& n : worst)
                    if (n != want) without.push_back(n);
                if (ua::pick(without, want) >= 0) bad++, sample = want + " (missing)";
                for (ua::Platform p : {ua::Platform::Windows, ua::Platform::Linux})
                    for (size_t c = 0; c < 5; c++)
                        if (ua::nameFor("RedThree", kBuilds[c].id, kBuilds[c].usa, p) == want) bad++, sample = want + " (a desktop name)";
            }
        check(bad == 0, "Android: each of 5 releases x 2 processors names its own APK, finds it, none when missing",
              bad ? sample : "RedThree-<ID>-android-<arm64|x86_64>.apk");
    }
    // A USA-only release (as 0.3.1): the other builds find nothing, USA finds its own
    const Names usaOnly = {"RedThree-windows-x64.zip", "RedThree-x86_64.AppImage", "RedThree-linux-x64.zip", "SHA256SUMS.txt"};
    for (size_t b = 0; b < 5; b++) {
        const int i = ua::pick(usaOnly, ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, ua::Platform::Windows));
        const std::string got = i < 0 ? "(none)" : usaOnly[size_t(i)];
        check(got == (b == 0 ? "RedThree-windows-x64.zip" : "(none)"), std::string("USA-only release: ") + kBuilds[b].id + " Windows", got);
    }
    // The first cause: the names before ce8ba206a (ID in the middle) on 0.3.1's updater
    const Names oldNames = {"RedThree-windows-x64.zip", "RedThree-GLRP64-windows-x64.zip", "RedThree-GLRF64-windows-x64.zip",
                            "RedThree-GLRD64-windows-x64.zip", "RedThree-GWXJ13-windows-x64.zip"};
    check(v031::pickAsset(oldNames, true) != "RedThree-windows-x64.zip", "old names (ID in the middle) on 0.3.1's updater: not the USA zip",
          v031::pickAsset(oldNames, true));

    // --- SHA256SUMS.txt: one line per file of the release, every line style --------------------
    {
        std::string sums;
        Names files;
        for (const std::string& n : worst)
            if (n != "SHA256SUMS.txt") files.push_back(n);
        std::vector<std::string> hashes;
        for (size_t i = 0; i < files.size(); i++) {
            char h[65];
            for (int c = 0; c < 64; c++) h[c] = "0123456789abcdef"[(i * 7 + size_t(c) * 3) % 16];
            h[64] = 0;
            hashes.push_back(h);
            // text mode, binary mode, CRLF and LF lines mixed
            sums += hashes.back() + (i % 3 == 1 ? " *" : "  ") + files[i] + (i % 2 ? "\r\n" : "\n");
        }
        int bad031 = 0, badNew = 0;
        for (size_t i = 0; i < files.size(); i++) {
            if (ua::checksumFor(sums, files[i]) != hashes[i]) badNew++;
            if (files[i] == "RedThree-windows-x64.zip" || files[i] == "RedThree-x86_64.AppImage")
                if (v031::checksum(sums, files[i]) != hashes[i]) bad031++;
        }
        check(badNew == 0, "sums (ua::checksumFor): every file's own line, " + std::to_string(files.size()) + " lines", std::to_string(badNew) + " wrong");
        check(bad031 == 0, "sums (0.3.1 verbatim): USA zip and AppImage lines among all the others", std::to_string(bad031) + " wrong");
        check(v031::checksum(sums, "RedThree-GLRP64.zip").empty() && ua::checksumFor(sums, "GLRP64-WindowsPC.zip").empty(),
              "sums: a tail of a listed name is not a match (0.3.1 and 0.3.2)", "(empty)");
    }
    {
        const std::string h1(64, 'a'), h2(64, 'b'), h3(64, 'c');
        const std::string sums = h2 + "  RedThree-GLRP64-WindowsPC.zip\r\n" + h3 + "  X-RedThree-windows-x64.zip\r\n" + h1 + "  RedThree-windows-x64.zip\r\n";
        check(ua::checksumFor(sums, "RedThree-windows-x64.zip") == h1 && v031::checksum(sums, "RedThree-windows-x64.zip") == h1,
              "sums: USA zip (a name ending in it is not it; 0.3.1 and 0.3.2)", h1.substr(0, 8));
        check(ua::checksumFor(sums, "RedThree-GLRD64-WindowsPC.zip").empty(), "sums: Germany zip not listed: no checksum", "(empty)");
    }

    // --- Every build's updater (ua::choose, as update.cpp's check calls it) over releases with all,
    // some or none of the builds' files: since 0.3.2 every disc release has an updater (game.h), and
    // each takes only its own file. A build whose file is missing gets no update (the release page).
    {
        int bad = 0, cases = 0, installs = 0, noAssets = 0;
        std::string sample;
        // mask bit b (0..4): build b's Windows zip is in the release; bit 5+b: its AppImage
        for (int mask = 0; mask < (1 << 10); mask++) {
            Names files;
            for (size_t b = 0; b < 5; b++) {
                if (mask & (1 << b)) files.push_back(expectWin[b]);
                if (mask & (1 << (5 + b))) files.push_back(expectLinux[b]);
            }
            if (mask & 1) files.push_back("RedThree-linux-x64.zip");  // (the Deck zip with the USA zip)
            if (mask % 7 == 0) files.insert(files.end(), experimental.begin(), experimental.end());
            if (mask % 5 == 0)
                for (const Build& b : kBuilds) {
                    files.push_back(std::string("RedThree-") + b.id + "-android-arm64.apk");
                    files.push_back(std::string("RedThree-") + b.id + "-android-x86_64.apk");
                }
            // SHA256SUMS.txt with a line for every file (hash = the file's name, hashed simply)
            std::string sums;
            auto hashOf = [](const std::string& n) {
                std::string h(64, '0');
                size_t x = std::hash<std::string>{}(n);
                for (int c = 0; c < 64; c++) h[size_t(c)] = "0123456789abcdef"[(x >> ((c % 16) * 4)) & 15];
                return h;
            };
            for (size_t i = 0; i < files.size(); i++) sums += hashOf(files[i]) + (i % 2 ? " *" : "  ") + files[i] + (i % 3 ? "\r\n" : "\n");
            files.push_back("SHA256SUMS.txt");
            for (int k = 0; k < 3; k++) {
                const Names list = ordered(files, k);
                for (size_t b = 0; b < 5; b++)
                    for (ua::Platform p : {ua::Platform::Windows, ua::Platform::Linux}) {
                        const bool win = p == ua::Platform::Windows;
                        const std::string want = ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, p);
                        const bool present = mask & (1 << (win ? b : 5 + b));
                        const ua::Choice c = ua::choose(list, want, true, true);
                        const ua::Choice off = ua::choose(list, want, false, true);   // a copy that cannot replace itself
                        const ua::Choice nos = ua::choose(list, want, true, false);   // a release without SHA256SUMS.txt
                        cases++;
                        bool ok = c.install == present && c.noAsset == !present && !c.noSums;
                        ok = ok && (c.own < 0 || list[size_t(c.own)] == want);       // never another release's file
                        ok = ok && (!present || ua::checksumFor(sums, list[size_t(c.own)]) == hashOf(want));
                        ok = ok && !off.install && !off.noAsset && !off.noSums;
                        ok = ok && !nos.install && nos.noSums == present && nos.noAsset == !present;
                        if (!ok) bad++, sample = want + " mask " + std::to_string(mask);
                        installs += c.install;
                        noAssets += c.noAsset;
                    }
                // 0.3.1 (verbatim) in the same releases: the USA file or nothing
                const std::string w031 = v031::pickAsset(list, true), l031 = v031::pickAsset(list, false);
                if (!(w031 == ((mask & 1) ? "RedThree-windows-x64.zip" : "")) || !(l031 == ((mask & (1 << 5)) ? "RedThree-x86_64.AppImage" : "")))
                    bad++, sample = "0.3.1 mask " + std::to_string(mask) + ": " + w031 + " / " + l031;
            }
        }
        check(bad == 0, "every build, every mix of the 10 files present (1024 releases x 3 orders): own file or none",
              bad ? sample : std::to_string(cases) + " cases, " + std::to_string(installs) + " installs, " + std::to_string(noAssets) + " no-file");
    }
    // The three releases by name, each build in turn (the table in the notes)
    {
        const Names all = worst;
        const Names usaOnlyRel = {"RedThree-windows-x64.zip", "RedThree-x86_64.AppImage", "RedThree-linux-x64.zip", "SHA256SUMS.txt"};
        const Names someRel = {"RedThree-windows-x64.zip", "RedThree-x86_64.AppImage", "RedThree-GLRP64-WindowsPC.zip",
                               "RedThree-GWXJ13-WindowsPC.zip", "RedThree-GLRP64-linux.AppImage", "SHA256SUMS.txt"};
        struct Rel {
            const char* what;
            const Names* names;
        };
        for (const Rel& r : {Rel{"all files", &all}, Rel{"USA files only", &usaOnlyRel}, Rel{"USA + Europe + Japan zips, Europe AppImage", &someRel}})
            for (size_t b = 0; b < 5; b++)
                for (ua::Platform p : {ua::Platform::Windows, ua::Platform::Linux}) {
                    const std::string want = ua::nameFor("RedThree", kBuilds[b].id, kBuilds[b].usa, p);
                    std::string got = "(none)";
                    bool ok = true;
                    for (int k = 0; k < 20; k++) {
                        const Names list = ordered(*r.names, k);
                        const ua::Choice c = ua::choose(list, want, true, true);
                        const std::string g = c.install ? list[size_t(c.own)] : c.noAsset ? "(none: the release page)" : "?";
                        if (k == 0) got = g;
                        ok = ok && g == got && (c.install ? g == want : !contains(list, want));
                    }
                    check(ok, std::string(r.what) + ": " + kBuilds[b].id + (p == ua::Platform::Windows ? " Windows" : " Linux"), got);
                }
    }

    // --- RecompLauncher MODEL (third-party behavior traced by hand; see namespace rl) -------------
    // Scores, for the record and for the reason of the names
    check(rl::score("RedThree-windows-x64.zip", "windows", "x64") == 1082, "launcher model: USA zip scores 1082 on Windows",
          std::to_string(rl::score("RedThree-windows-x64.zip", "windows", "x64")));
    check(rl::score("RedThree-GLRP64-WindowsPC.zip", "windows", "x64") == 1012, "launcher model: RedThree-GLRP64-WindowsPC.zip scores 1012 (no OS/arch word)",
          std::to_string(rl::score("RedThree-GLRP64-WindowsPC.zip", "windows", "x64")));
    check(rl::score("RedThree-GLRP64-win64.zip", "windows", "x64") == 1082 && rl::score("RedThree-GLRP64-pc.zip", "windows", "x64") == 1062,
          "launcher model: -win64.zip ties the USA zip, -pc.zip has an OS word (why not those)",
          std::to_string(rl::score("RedThree-GLRP64-win64.zip", "windows", "x64")) + " / " + std::to_string(rl::score("RedThree-GLRP64-pc.zip", "windows", "x64")));
    check(rl::score("RedThree-x86_64.AppImage", "linux", "x64") == 1084 && rl::score("RedThree-GLRP64-linux.AppImage", "linux", "x64") == 1064 &&
              rl::score("RedThree-GLRP64-amd64.AppImage", "linux", "x64") == 1084,
          "launcher model: AppImage USA 1084, -linux 1064, -amd64 would tie (1084)",
          std::to_string(rl::score("RedThree-GLRP64-linux.AppImage", "linux", "x64")));
    check(rl::score("RedThree-GLRP64-WindowsPC.zip", "linux", "x64") == 1008 && !rl::saysOs("RedThree-GLRP64-WindowsPC.zip", "linux"),
          "launcher model: regional zip on Linux 1008, says no system (dropped beside files that do)", "");

    // The hazard the names fix: ce8ba206a's names, USA Windows install updating, no catalog pattern
    {
        Names prev = {"RedThree-windows-x64.zip", "RedThree-x86_64.AppImage", "RedThree-linux-x64.zip", "SHA256SUMS.txt"};
        for (const char* id : {"GLRP64", "GLRF64", "GLRD64", "GWXJ13"}) prev.push_back(std::string("RedThree-windows-x64-") + id + ".zip");
        const rl::Outcome o = rl::install(prev, "windows", "", "RedThree-windows-x64.zip");
        check(o.file == "RedThree-windows-x64-GLRD64.zip", "launcher model, ce8ba206a names: USA update goes to the German zip (the bug)", o.file);
        // and the first suggestion with the -win64 names depends on upload order (a tie: the last one)
        Names win64 = {"RedThree-GLRP64-win64.zip", "RedThree-windows-x64.zip"};
        const rl::Outcome f = rl::install(win64, "windows", "", "");
        check(f.kind == rl::Outcome::Ask && f.file == "RedThree-windows-x64.zip", "launcher model, -win64 names: first install asks, suggests the last of the tie",
              f.file);
        std::reverse(win64.begin(), win64.end());
        check(rl::install(win64, "windows", "", "").file == "RedThree-GLRP64-win64.zip", "launcher model, -win64 names, other order: suggests the Europe zip",
              rl::install(win64, "windows", "", "").file);
    }

    // The final list: a USA copy on Windows and on Linux, every catalog pattern tried, many orders
    struct Case {
        const char* os;
        const char* installed;  // "" = first install
        const char* want;       // the file installed (Silent/Update) or suggested (Ask)
    };
    const Case cases[] = {
        {"windows", "", "RedThree-windows-x64.zip"},
        {"windows", "RedThree-windows-x64.zip", "RedThree-windows-x64.zip"},
        {"linux", "", "RedThree-x86_64.AppImage"},
        {"linux", "RedThree-x86_64.AppImage", "RedThree-x86_64.AppImage"},
        {"linux", "RedThree-linux-x64.zip", "RedThree-linux-x64.zip"},
    };
    // No pattern; the USA names exactly; broad wildcards that also match the other releases' files
    const char* patternsWin[] = {"", "RedThree-windows-x64.zip", "RedThree-*.zip", "*.zip", "*", "RedThree-*windows*.zip", "RedThree*"};
    const char* patternsLinux[] = {"", "RedThree-x86_64.AppImage", "RedThree-*.AppImage", "*.AppImage", "*", "RedThree-*", "RedThree-linux-x64.zip"};
    const std::vector<std::pair<const char*, const Names*>> lists = {
        {"main", &mainRelease}, {"main + regional AppImages", &withAppImages}, {"main + AppImages + APKs", &everything}};
    for (const auto& [listName, list] : lists)
        for (const Case& c : cases) {
            const bool win = !strcmp(c.os, "windows");
            int bad = 0, regionalOffered = 0, runs = 0;
            std::string sample;
            std::set<int> kinds;
            for (const char* pat : win ? patternsWin : patternsLinux) {
                for (int k = 0; k < kOrders; k++) {
                    const Names order = ordered(*list, k);
                    const rl::Outcome o = rl::install(order, c.os, pat, c.installed);
                    runs++;
                    kinds.insert(o.kind);
                    if (o.kind == rl::Outcome::None) continue;  // the pattern names no file here: nothing installed
                    // Never anything but a USA file; and the expected one whenever the pattern lets it be
                    // (a pattern naming only the Deck zip gives an AppImage copy the Deck zip: still USA)
                    const bool usaFile = o.file == "RedThree-windows-x64.zip" || o.file == "RedThree-x86_64.AppImage" || o.file == "RedThree-linux-x64.zip";
                    const bool wantPossible = !*pat || contains(rl::named(order, pat), c.want);
                    if (!usaFile || (wantPossible && o.file != c.want)) bad++, sample = std::string(pat) + " -> " + o.file;
                    for (const std::string& f : o.offered)
                        if (std::find(expectWin.begin() + 1, expectWin.end(), f) != expectWin.end() ||
                            std::find(expectLinux.begin() + 1, expectLinux.end(), f) != expectLinux.end())
                            regionalOffered++;
                }
            }
            std::string how;
            for (int kd : kinds) how += std::string(how.empty() ? "" : "/") + (kd == 0 ? "none" : kd == 1 ? "silent" : kd == 2 ? "update" : "ask");
            check(bad == 0,
                  std::string("launcher model, ") + listName + ", USA " + c.os + (*c.installed ? " update of " + std::string(c.installed) : " first install") +
                      ": " + c.want,
                  bad ? sample : how + ", " + std::to_string(runs) + " runs");
            // Windows: no other release's zip is ever even offered. Linux first install with regional
            // AppImages uploaded: they are listed below the suggested USA AppImage (the player's pick)
            if (win || std::string(listName) == "main")
                check(regionalOffered == 0, std::string("launcher model, ") + listName + ", " + c.os + (*c.installed ? " update" : " first install") +
                                                ": no other release's file offered", std::to_string(regionalOffered));
        }
    // What the launcher shows a Linux first install when regional AppImages are uploaded (for the notes)
    {
        const rl::Outcome o = rl::install(withAppImages, "linux", "", "");
        printf("info  launcher model, Linux first install with regional AppImages: suggests %s; lists %s\n", o.file.c_str(), join(o.offered).c_str());
    }
    // Experimental zips in the SAME release as main (why they go in a separate pre-release): a first
    // install's suggestion is the last of the tied *-win64.zip / USA files, so it depends on the order
    {
        Names mixed = mainRelease;
        mixed.push_back("RedThree-ExperimentalVR-GLRD64-win64.zip");
        const rl::Outcome o = rl::install(mixed, "windows", "", "");
        check(o.kind == rl::Outcome::Ask && o.file == "RedThree-ExperimentalVR-GLRD64-win64.zip",
              "launcher model, Experimental zip in the main release: first install suggests it (keep them apart)", o.file);
        const rl::Outcome u = rl::install(mixed, "windows", "", "RedThree-windows-x64.zip");
        check(u.file == "RedThree-windows-x64.zip", "launcher model, Experimental zip in the main release: a USA update stays USA", u.file);
    }

    printf("%s: %d failed of %d\n", s_failed ? "FAILED" : "all passed", s_failed, s_checks);
    return s_failed ? 1 : 0;
}
