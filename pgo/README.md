# PGO profiles

The profiles the Windows release builds are optimized with (`cmake/r2_lto_pgo.cmake`):

| File | Release | Discs |
|---|---|---|
| `red_three.profdata` | USA | GLRE64 |
| `red_three_eu.profdata` | Europe | GLRP64, GLRF64, GLRD64 |
| `red_three_jp.profdata` | Japan | GWXJ13 |
| `red_three_linux.profdata` | USA, Linux and Steam Deck | GLRE64 |

Made with LLVM 19 (`llvm-profdata merge`): another major version of clang does not read them.
That version is `R2_PGO_PROFILE_LLVM` in `cmake/r2_lto_pgo.cmake`: change both when the profiles
are made with another LLVM.

**Used automatically by Windows release builds.** With `-DR2_RELEASE=ON`, clang-cl (or clang) on
Windows, `R2_PGO_GEN` off and `R2_PGO_USE` empty, configure picks the file of `R2_GAME` from the
table above, if it is there, and says so (`R2_PGO_AUTO: ...`). If clang's major version is not
`R2_PGO_PROFILE_LLVM` it warns and builds without a profile. `-DR2_PGO_AUTO=OFF` turns this off;
an explicit `-DR2_PGO_USE=<path>` always wins. macOS, Android and non-release builds never use
them.

**Linux and the Steam Deck** have their own profile, `red_three_linux.profdata`: the Windows ones
cannot be read there (other function names, another LLVM). `tools/steamdeck_build.sh --release`
uses it, with ThinLTO, when the major version of the clang building is the one in
`red_three_linux.llvm` (and llvm-ar is there); otherwise it says so and builds without either. It
was made in WSL (Ubuntu 24.04's clang) with an instrumented build (`-DR2_PGO_GEN=ON`) playing the
same two training runs in a Linux VM with software Vulkan, then `llvm-profdata merge` of that LLVM. The pick is not stored in the cache, so a build folder switched back to
`R2_RELEASE=OFF` drops it; a changed profile reruns configure (its SHA-256 is printed) and
recompiles the game.

**Make them again for every release.** A function changed since its profile was made is compiled
as without one, silently, so an old profile loses its effect as the code changes. For each of the
three: build with `-DR2_PGO_GEN=ON` (same `R2_FLAT_CALLS` setting as the release), play the
training runs (Hoth and Trials of a Jedi, to gameplay), then
`llvm-profdata merge -o <file> red_three-*.profraw`.

Measured for 0.3.2 (USA, Hoth, uncapped, three alternating pairs): the game thread's time a frame
about 20% lower with the profile than without.
