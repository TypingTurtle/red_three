#!/bin/bash
# tools/hle_test/run.sh <gen dir> [iterations]: builds the R2_PERF_HLE proof (harness.cpp) with
# the translated functions extracted from the generated code (as hooked: f_<addr>_orig, or not),
# with the game code's compiler options, and runs it. R2_TEST_DEFS: the build's memory options,
# as CMake passes them (the release default: "-DR2_FAST_MEM=1 -DR2_NO_STORE_WATCH=1"; empty: the
# plain build, which also tests the R2_WATCH stores).
set -e
gen=${1:?gen dir}
iters=${2:-200000}
src=$(cd "$(dirname "$0")/../.." && pwd)
out=$(mktemp -d /tmp/hle_test.XXXXXX)
trap 'rm -rf "$out"' EXIT
python3 - "$gen" "$out/orig.cpp" <<'EOF'
import glob, sys
gen, out = sys.argv[1], sys.argv[2]
want = ["8003EBA8", "8003E7A0", "8004136C"]
parts = ['#include "ctx.h"\nnamespace rt {\n']
for a in want:
    for suffix in ("_orig", ""):  # hooked (regenerated) or not
        head = "void f_%s%s(Ctx& c) {" % (a, suffix)
        found = None
        for p in sorted(glob.glob(gen + "/code_*.cpp")):
            t = open(p).read()
            i = t.find("\n" + head + "\n")
            if i >= 0:
                found = t[i + 1:t.find("\n}\n", i) + 3].replace(head, "void f_%s(Ctx& c) {" % a)
                break
        if found:
            parts.append(found + "\n")
            break
    else:
        sys.exit("f_%s not found" % a)
parts.append("}\n")
open(out, "w").write("".join(parts))
EOF
flags="-O2 -std=gnu++20 -march=x86-64-v3 -ffp-contract=off -fno-strict-aliasing -fno-stack-protector -fcf-protection=none -fno-pie -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable ${R2_TEST_DEFS-}"
clang++ $flags -I"$src/src/runtime" -c "$out/orig.cpp" -o "$out/orig.o"
clang++ $flags -I"$src/src/runtime" -c "$src/tools/hle_test/harness.cpp" -o "$out/harness.o"
clang++ -no-pie "$out/orig.o" "$out/harness.o" -o "$out/hle_test"
clang++ $flags -DPERF_HLE_BENCH -I"$src/src/runtime" -c "$src/tools/hle_test/harness.cpp" -o "$out/bench.o"
clang++ -no-pie "$out/orig.o" "$out/bench.o" -o "$out/hle_bench"
"$out/hle_test" "$iters"
"$out/hle_bench"
