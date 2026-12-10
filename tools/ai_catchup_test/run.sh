#!/bin/bash
# Audio catch-up test: builds ai_catchup_test.cpp with the real src/runtime/hw/hw.cpp and runs
# each case with catch-up (the default) and the old way (R2_AI_CATCHUP=0).
# Usage: tools/ai_catchup_test/run.sh <gen dir> <Aurora include dir> <SDL3 include dir>  (Linux, clang++)
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../src/runtime
gen=${1:?gen dir (funcs.h)}; aur=${2:?Aurora include dir}; sdl=${3:?SDL3 include dir}
out=$(mktemp -d /tmp/ai_catchup_test.XXXXXX)
trap 'rm -rf "$out"' EXIT
clang++ -O1 -std=c++20 -w -DR2_GAME_GLRE64=1 -DR2_GAME_ID=\"GLRE64\" -I"$src" -I"$gen" -I"$aur" -I"$sdl" \
    -o "$out/t" "$here/ai_catchup_test.cpp" "$src/hw/hw.cpp"
fail=0
for c in hitch stall skip bound; do
    "$out/t" $c || fail=1
    R2_AI_CATCHUP=0 "$out/t" $c || fail=1
done
[ $fail = 0 ] && echo "all passed" || echo "FAILED"
exit $fail
