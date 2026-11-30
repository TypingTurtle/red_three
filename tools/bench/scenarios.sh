#!/bin/bash
# Benchmark scenarios (Phase 1 of the performance work): fixed, scripted stretches of missions,
# booted from scratch with fixed inputs (no save states: they don't survive rebuilds).
#
#   scenarios.sh list
#   scenarios.sh run <scenario> <exe> <seconds> [ENV=...]   headless run (Linux, software GPU)
#   scenarios.sh request <scenario> [main|experimental] [seconds] [ref 1|2|3]
#                                     the tests\request.txt for Sam's PC (build watcher, mode "test")
#   scenarios.sh env <scenario> [ref 1|2|3]   the scenario's environment, one VAR=value a line
#   scenarios.sh summary <scenario> <bench.csv>   summarize.py over the scenario's steady range
#
# Every run is uncapped (R2_BENCH_UNCAP=1) with a per-frame CSV (R2_BENCH_CSV). R2_INPUT times
# count retraces (the VI's, as the CSV's "retrace" column), so the inputs land on the same game
# frames on any machine. A run also dumps one reference frame (R2_GX_DUMP=<frame>,1: the frame's
# picture and every GX command) after the steady range, so dumping never touches the measured
# frames: ref 1 by default, "ref 2" / "ref 3" (a separate run each) for the others.
#
# Memory card: the scenarios need missions unlocked past the first three. Headless runs use a copy
# of Sam's card (R2_CARD, default /home/claude/samcard/GLRE64_A.raw; the original is never
# touched); Sam's PC uses a copy of Playtesting's card. The mission select is a grid that does not
# wrap, so every route first presses into a corner (LEFT/DOWN many times) and counts from there:
# the start position (the last mission played) doesn't matter.
#
# Headless (wrap in the shared lock; each run needs ~2-3 GB and the disk is small):
#   flock /tmp/red3-heavy.lock tools/bench/scenarios.sh run dubrillion /home/claude/perf-bin/red_three 900
# Output: $R2_GAME/bench/<scenario>[_<tag>]/ (run.log, bench.csv, summary.txt, the ref frame's
# png/txt); the run's user and shader-cache folders are deleted. R2_BENCH_TAG=<tag> names the folder.

set -u
here=$(cd "$(dirname "$0")" && pwd)
game=${R2_GAME:-$HOME/game}

# --- the scenarios -------------------------------------------------------------------------------
# Each sets: DESC, INPUT (R2_INPUT), FROM/TO (the steady range, in retraces), REFS (3 frame
# numbers to dump, presented frames as R2_GX_DUMP counts them), SECS (headless wall seconds that
# reach past the last ref), PC_SECS (Sam's PC).
# Common opening: title screen, "press start", the save slot (Sam's first slot), into the mission
# select (presses spaced for the menus' loads; times are retraces).
BOOT="1130:A*4,1500:A*4,1800:A*4"

scenario() {
    case "$1" in
    *) echo "unknown scenario '$1' (scenarios.sh list)" >&2; return 1 ;;
    esac
}
SCENARIOS=""

# --- commands --------------------------------------------------------------------------------
cmd=${1:-list}; shift || true
case "$cmd" in
list)
    for s in $SCENARIOS; do scenario "$s"; printf '%-12s %s\n             steady retraces %s-%s, ref frames %s\n' "$s" "$DESC" "$FROM" "$TO" "$REFS"; done ;;
env)
    s=$1; ref=${3:-1}; scenario "$s" || exit 1
    set -- $REFS; eval "f=\${$ref}"
    printf 'R2_BENCH_UNCAP=1\nR2_INPUT=%s\nR2_GX_DUMP=%s,1\n' "$INPUT" "$f" ;;
request)
    s=$1; which=${2:-main}; ref=${4:-1}; scenario "$s" || exit 1
    secs=${3:-$PC_SECS}
    set -- $REFS; eval "f=\${$ref}"
    name="bench_$s"; [ "$ref" != 1 ] && name="${name}_ref$ref"
    printf 'name=%s\nexe=%s\nseconds=%s\nenv R2_BENCH_UNCAP=1\nenv R2_BENCH_CSV=bench.csv\nenv R2_INPUT=%s\nenv R2_GX_DUMP=%s,1\n' \
        "$name" "$which" "$secs" "$INPUT" "$f" ;;
summary)
    s=$1; scenario "$s" || exit 1
    python3 "$here/summarize.py" "$2" --from "$FROM" --to "$TO" --label "$s" ;;
run)
    s=$1; exe=$2; secs=$3; shift 3; scenario "$s" || exit 1
    ref=1; extra=()
    for a in "$@"; do case "$a" in REF=*) ref=${a#REF=} ;; *) extra+=("$a") ;; esac; done
    set -- $REFS; eval "f=\${$ref}"
    tag=${R2_BENCH_TAG:-}; out="$game/bench/$s${tag:+_$tag}"; [ "$ref" != 1 ] && out="${out}_ref$ref"
    name="bench_${s}${tag:+_$tag}"
    rm -rf "$out"; mkdir -p "$out"
    # the run's user folder: a copy of the card (never the original)
    src="$game/runs/$name.src"; rm -rf "$src"; mkdir -p "$src/saves"
    cp "${R2_CARD:-/home/claude/samcard/GLRE64_A.raw}" "$src/saves/GLRE64_A.raw"; chmod u+w "$src/saves/GLRE64_A.raw"
    R2_GAME="$game" R2_EXE="$exe" R2_USER="$src" "$here/../headless/run.sh" "$name" "$secs" \
        R2_BENCH_UNCAP=1 R2_BENCH_CSV="$out/bench.csv" R2_INPUT="$INPUT" R2_GX_DUMP="$f,1" "${extra[@]}"
    cp "$game/runs/$name.log" "$out/run.log"
    cp "$game/runs/$name.user/logs/"gx_frame_* "$out/" 2>/dev/null
    rm -rf "$game/runs/$name.user" "$game/runs/$name.cache" "$game/runs/$name.src" "$game/runs/$name.log"
    python3 "$here/summarize.py" "$out/bench.csv" --from "$FROM" --to "$TO" --label "$s" | tee "$out/summary.txt"
    ls "$out" | grep -q "gx_frame_$f.png" && echo "ref frame $f dumped" || echo "ref frame $f NOT dumped (run too short?)" ;;
*) echo "usage: scenarios.sh list|run|request|env|summary ..." >&2; exit 1 ;;
esac
