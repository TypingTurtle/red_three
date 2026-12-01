#!/bin/bash
# R2_FAST_MEM equivalence test: builds fastmem_equiv.cpp with the real src/runtime/vm.cpp twice
# (default build, -DR2_FAST_MEM=1) and compares their logs over random seeds.
# Usage: tools/fastmem_test/run.sh [seeds] [steps]   (Linux, clang++)
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../src/runtime
out=${TMPDIR:-/tmp}/fastmem_test.$$
mkdir -p "$out"
trap 'rm -rf "$out"' EXIT
flags="-O2 -std=gnu++20 -march=x86-64-v3 -fno-strict-aliasing -DR2_GAME_GLRE64=1 -DR2_GAME_ID=\"GLRE64\" -I$src"
for mode in default fast fastnw; do
    d=""; [ $mode = fast ] && d="-DR2_FAST_MEM=1"; [ $mode = fastnw ] && d="-DR2_FAST_MEM=1 -DR2_NO_STORE_WATCH=1"
    clang++ $flags $d -o "$out/$mode" "$here/fastmem_equiv.cpp" "$src/vm.cpp" "$here/stubs.cpp"
done
seeds=${1:-20}; steps=${2:-200000}; fail=0
for s in $(seq 1 "$seeds"); do
    for env in "" "WATCH=1" "R2_RWATCH=7F003F00,200"; do
        env $env "$out/default" $s $steps > "$out/a.log"
        env $env "$out/fast" $s $steps > "$out/b.log"
        # (without the store watch: the same but the watch lines, so only without WATCH)
        if [ -z "$env" ]; then "$out/fastnw" $s $steps > "$out/c.log"; else cp "$out/a.log" "$out/c.log"; fi
        if ! cmp -s "$out/a.log" "$out/b.log" || ! cmp -s "$out/a.log" "$out/c.log"; then
            echo "seed $s [$env]: DIFFERENT"; diff "$out/a.log" "$out/b.log" | head -5; diff "$out/a.log" "$out/c.log" | head -5; fail=1
        else
            echo "seed $s [$env]: identical ($(wc -l < "$out/a.log") lines, $(grep -c '^DSI' "$out/a.log") faults, $(grep -c '^burst' "$out/a.log") bursts, $(tail -1 "$out/a.log"))"
        fi
    done
done
exit $fail
