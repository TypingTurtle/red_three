#!/bin/bash
# R2_FLAT_CALLS equivalence test: builds flatcalls_test.cpp with the real src/runtime/cpu.cpp
# twice (default build, -DR2_FLAT_CALLS=1) and compares what every indirect call ran, over
# random seeds; the flat build also with R2_FLAT_CALLS=0 and with R2_FLAT_CALLS_CHECK=1 (whose
# own check must report no mismatch). Last, a flat range shifted on purpose must show.
# Usage: tools/flatcalls_test/run.sh [gen dir] [seeds] [calls]   (Linux, clang++)
#   gen dir: the function addresses of its table.cpp (the game's layout); without it, a layout
#   like the game's (main code at 7F200000, the DOL at 80003100, resource code at 90000000).
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../src/runtime
out=${TMPDIR:-/tmp}/flatcalls_test.$$
mkdir -p "$out"
trap 'rm -rf "$out"' EXIT
gen=${1:-}; seeds=${2:-5}; calls=${3:-2000000}
[ "$calls" -lt 1100000 ] && calls=1100000  # (the check reports at 2^20 calls)
python3 - "$gen" "$out/table_test.cpp" <<'PY'
import random, re, sys
gen, dst = sys.argv[1], sys.argv[2]
if gen:
    t = open(gen + "/table.cpp").read()
    t = t[t.index("g_funcTable[]"):t.index("g_funcCount")]
    addrs = sorted({int(a, 16) for a in re.findall(r"\{0x([0-9A-Fa-f]{8})u, f_", t)})
else:
    r = random.Random(7); addrs = set()
    for base, end, n in ((0x7F200000, 0x7F6669BC, 18000), (0x80003100, 0x80041BCC, 1100), (0x90000000, 0x901FBD04, 420)):
        addrs |= {base, end - 4} | {base + 4 * r.randrange((end - base) // 4) for _ in range(n)}
    addrs = sorted(addrs)
with open(dst, "w") as f:
    f.write('#include "flatcalls_test.h"\n#include "table.h"\nnamespace rt {\nconst FuncEntry g_funcTable[] = {\n')
    for i, a in enumerate(addrs): f.write("    {0x%08Xu, tf<%d>},\n" % (a, i % 1024))
    f.write("};\nconst u32 g_funcCount = %d;\nconst FuncEntry g_origTable[] = {{0, nullptr}};\n}\n" % len(addrs))
print("%d functions%s" % (len(addrs), " from " + gen if gen else " (synthetic layout)"))
PY
flags="-O2 -std=gnu++20 -march=x86-64-v3 -fno-strict-aliasing -DR2_GAME_GLRE64=1 -DR2_GAME_ID=\"GLRE64\" -DR2_FAST_MEM=1 -DR2_NO_STORE_WATCH=1 -I$src -I$here"
for mode in default flat; do
    d=""; [ $mode = flat ] && d="-DR2_FLAT_CALLS=1"
    clang++ $flags $d -o "$out/$mode" "$here/flatcalls_test.cpp" "$src/cpu.cpp" "$out/table_test.cpp"
done
fail=0
for s in $(seq 1 "$seeds"); do
    "$out/default" $s $calls > "$out/a.log" 2> "$out/a.err"
    "$out/flat" $s $calls > "$out/b.log" 2> "$out/b.err"
    R2_FLAT_CALLS=0 "$out/flat" $s $calls > "$out/c.log" 2> "$out/c.err"
    R2_FLAT_CALLS_CHECK=1 "$out/flat" $s $calls > "$out/d.log" 2> "$out/d.err"
    ok=1
    for x in b c d; do cmp -s "$out/a.log" "$out/$x.log" || { echo "seed $s: $x DIFFERENT"; diff "$out/a.log" "$out/$x.log" | head -5; ok=0; }; done
    grep -q "MISMATCH" "$out/d.err" && { echo "seed $s: check mismatches"; grep MISMATCH "$out/d.err" | head -5; ok=0; }
    grep -q " 0 mismatches" "$out/d.err" || { echo "seed $s: no check summary"; cat "$out/d.err"; ok=0; }
    if [ $ok = 1 ]; then
        echo "seed $s: identical ($(grep -c ' fn ' "$out/a.log") fn / $(grep -c interp "$out/a.log") interp / $(grep -c fatal "$out/a.log") fatal in the printed calls, $(tail -1 "$out/a.log")); $(tail -1 "$out/d.err")"
    else fail=1; fi
done
head -1 "$out/b.err"
# the test of the test: a flat range off by a word must differ from the default build
"$out/flat" 1 $calls corrupt > "$out/e.log" 2>/dev/null || true
if cmp -s "$out/a.log" "$out/e.log"; then echo "corrupt run: NOT DETECTED"; fail=1; else echo "corrupt run: detected (as it must be)"; fi
exit $fail
