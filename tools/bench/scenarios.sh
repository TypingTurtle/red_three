#!/bin/bash
# Benchmark scenarios (Phase 1 of the performance work): fixed, scripted stretches of missions,
# booted from scratch with fixed inputs (no save states: they don't survive rebuilds).
#
#   scenarios.sh list
#   scenarios.sh run <scenario> <exe> <seconds> [ENV=...]   headless run (Linux, software GPU)
#   scenarios.sh request <scenario> [main|experimental] [seconds] [CARD=<card path on the PC>]
#                                     the tests\request.txt for the test PC (build watcher, mode "test")
#   scenarios.sh env <scenario>       the scenario's environment, one VAR=value a line
#   scenarios.sh summary <scenario> <bench.csv>   summarize.py over the scenario's steady range
#
# Every run is uncapped from its start (R2_BENCH_UNCAP=1: retraces on demand, one a frame, so the
# game's time step is 1/59.94 s however long a frame takes) with a per-frame CSV (R2_BENCH_CSV).
# R2_INPUT times count retraces (the VI's, as the CSV's "retrace" column), so with the uncap the
# inputs land on the same game frames on any machine. (Uncapping only after the mission loaded,
# e.g. R2_BENCH_UNCAP=5600, left the menus at the host's pace: on the slow headless machine the
# craft-select screen ran at 6 fps, an A press was lost and the B hold backed out of Relics of
# Geonosis to the mission select. From the start, all routes launched in every run; no FATAL.)
# A run also dumps three reference frames after the steady range (so dumping never touches the
# measured frames): R2_GX_DUMP=r<retrace>;r<retrace>;r<retrace>,1, the first frame presented at or
# after each retrace (its picture and every GX command). Retraces, not frame numbers: before the
# uncap point frames follow the host's speed, so a frame number lands on a different moment on
# each machine. (The r form needs runtime support; a build without it dumps frame 0 only.)
#
# Memory card: the scenarios need missions past the first three. Headless runs use a copy of a playtester's
# card (R2_CARD, default /home/claude/samcard/GLRE64_A.raw, Nov 28; the original is never
# touched); the test PC uses a copy of Playtesting's card unless the request names one (CARD=...,
# R2_CARD_A). The routes start from where the mission select opens on a playtest's Nov 28 card (Death
# Star Rescue, the last mission he played): a card that opens elsewhere takes a different path.
# The mission select on that card (no wrap; presses into an edge do nothing):
#   Escape from Hoth - Battlefield Hoth - Speeder Bike Pursuit - Guns of Dubrillion   (LEFT/RIGHT)
#   Battlefield Hoth: UP Trials of a Jedi, UP The Sarlacc Pit; DOWN Extraction from Ralltiir,
#   DOWN Defenders of Ralltiir;  Defenders of Ralltiir - Death Star Rescue - Relics of Geonosis (LEFT/RIGHT)
#
# Headless (wrap in the shared lock; each run needs ~2-3 GB and the disk is small):
#   flock /tmp/red3-heavy.lock tools/bench/scenarios.sh run hoth /home/claude/perf-bin/red_three 900
# Output: $R2_GAME/bench/<scenario>[_<tag>]/ (run.log, bench.csv, summary.txt, the reference dumps);
# the run's user and shader-cache folders are deleted. R2_BENCH_TAG=<tag> names the folder.
# Determinism: compare.py <dirA> <dirB> (draws per retrace, the dumps byte for byte).

set -u
here=$(cd "$(dirname "$0")" && pwd)
game=${R2_GAME:-$HOME/game}

# --- the scenarios -------------------------------------------------------------------------------
# Each sets: DESC, INPUT (R2_INPUT), UNCAP (R2_BENCH_UNCAP, default 1), FROM/TO (the steady range, in retraces), REFS (3 frame
# retraces to dump), SECS (headless wall seconds that
# reach past the last ref), PC_SECS (the test PC).
# Common opening: title screen, "press start", the save slot (a playtest's first slot), into the mission
# select (presses spaced for the menus' loads; times are retraces).
BOOT="1130:A*4,1500:A*4,1800:A*4"

# launch <presses>: from the mission select (opening on Death Star Rescue, as a playtest's card does)
# the moves to a mission, 130 retraces apart (the menu drops presses while the room turns), then
# A x4 (select, craft, start; the extra A is harmless) and B held through the intro cinematic
# (the skip). Ends at retrace LAUNCHED (the input after the skip may start there).
launch() {
    local r=2400 d
    INPUT=$BOOT
    for d in "$@"; do INPUT="$INPUT,$r:$d*6"; r=$((r + 130)); done
    r=$((r + 100))
    for d in 1 2 3 4; do INPUT="$INPUT,$r:A*4"; r=$((r + 300)); done
    INPUT="$INPUT,$r:B*2500"
}

refs_dump() { local r d=""; for r in $REFS; do d="${d}r$r;"; done; echo "${d%;},1"; }

scenario() {
    UNCAP=1
    case "$1" in
    geonosis)
        DESC="Relics of Geonosis (bonus): X-wing, steady left turn through the asteroid field by the planet"
        launch RIGHT
        INPUT="$INPUT,6500:SLEFT*3000"
        FROM=7000 TO=9000 REFS="9050 9150 9250" SECS=1000 PC_SECS=420 ;;
    dubrillion)
        DESC="Guns of Dubrillion: the opening AT-ST on the gun platform, turning in a steady circle"
        launch LEFT UP UP RIGHT RIGHT
        INPUT="$INPUT,6500:SLEFT*3000"
        FROM=6800 TO=8800 REFS="8850 8950 9050" SECS=1000 PC_SECS=420 ;;
    hoth)
        DESC="Battlefield Hoth (bonus; the heavy one): Luke on foot among the AT-ATs, running a steady left circle"
        launch LEFT UP UP
        INPUT="$INPUT,6500:SLEFT*3000"
        FROM=6800 TO=8800 REFS="8850 8950 9050" SECS=1000 PC_SECS=420 ;;
    trials)
        DESC="Trials of a Jedi (on foot): Luke in the Dagobah forest (~8,500 draws), stick held left"
        launch LEFT UP UP UP
        INPUT="$INPUT,6500:SLEFT*3000"
        FROM=6800 TO=8800 REFS="8850 8950 9050" SECS=1000 PC_SECS=420 ;;
    *) echo "unknown scenario '$1' (scenarios.sh list)" >&2; return 1 ;;
    esac
}
SCENARIOS="dubrillion geonosis hoth trials"

# --- commands --------------------------------------------------------------------------------
cmd=${1:-list}; shift || true
case "$cmd" in
list)
    for s in $SCENARIOS; do scenario "$s"; printf '%-12s %s\n             steady retraces %s-%s, reference retraces %s\n' "$s" "$DESC" "$FROM" "$TO" "$REFS"; done ;;
env)
    s=$1; scenario "$s" || exit 1
    printf 'R2_BENCH_UNCAP=%s\nR2_INPUT=%s\nR2_GX_DUMP=%s\n' "$UNCAP" "$INPUT" "$(refs_dump)" ;;
request)
    s=$1; shift; which=main; secs=; scenario "$s" || exit 1
    card=
    for a in "$@"; do case "$a" in CARD=*) card=${a#CARD=} ;; main|experimental) which=$a ;; *) secs=$a ;; esac; done
    secs=${secs:-$PC_SECS}
    printf 'name=bench_%s\nexe=%s\nseconds=%s\nenv R2_BENCH_UNCAP=%s\nenv R2_BENCH_CSV=bench.csv\nenv R2_INPUT=%s\nenv R2_GX_DUMP=%s\n' \
        "$s" "$which" "$secs" "$UNCAP" "$INPUT" "$(refs_dump)"
    [ -n "$card" ] && printf 'env R2_CARD_A=%s\n' "$card"
    true ;;
summary)
    s=$1; scenario "$s" || exit 1
    python3 "$here/summarize.py" "$2" --from "$FROM" --to "$TO" --label "$s" ;;
run)
    s=$1; exe=$2; secs=$3; shift 3; scenario "$s" || exit 1
    extra=("$@")
    tag=${R2_BENCH_TAG:-}; out="$game/bench/$s${tag:+_$tag}"
    name="bench_${s}${tag:+_$tag}"
    rm -rf "$out"; mkdir -p "$out"
    # the run's user folder: a copy of the card (never the original)
    src="$game/runs/$name.src"; rm -rf "$src"; mkdir -p "$src/saves"
    cp "${R2_CARD:-/home/claude/samcard/GLRE64_A.raw}" "$src/saves/GLRE64_A.raw"; chmod u+w "$src/saves/GLRE64_A.raw"
    # stop the run once the last reference retrace is past (else it plays on to the timeout): the
    # game process is the one whose environment names this run's shader cache
    last=0; for r in $REFS; do last=$r; done
    ( while sleep 5; do
          t=$(tail -c 200 "$out/bench.csv" 2>/dev/null | tail -1 | cut -d, -f1)
          [ -n "$t" ] && [ "$t" -eq "$t" ] 2>/dev/null && [ "$t" -gt $((last + 60)) ] || continue
          for p in /proc/[0-9]*; do
              grep -qa "R2_CACHE_DIR=$game/runs/$name.cache/" "$p/environ" 2>/dev/null && kill -INT "${p#/proc/}" 2>/dev/null
          done
          break
      done ) &
    watcher=$!
    R2_GAME="$game" R2_EXE="$exe" R2_USER="$src" "$here/../headless/run.sh" "$name" "$secs" \
        R2_BENCH_UNCAP="$UNCAP" R2_BENCH_CSV="$out/bench.csv" R2_INPUT="$INPUT" R2_GX_DUMP="$(refs_dump)" "${extra[@]}"
    kill $watcher 2>/dev/null
    cp "$game/runs/$name.log" "$out/run.log"
    # (a run stopped by its timeout can leave the CSV's last line half written)
    python3 -c "import sys; p=sys.argv[1]; d=open(p,'rb').read(); open(p,'wb').write(d[:d.rfind(b'\\n')+1])" "$out/bench.csv"
    cp "$game/runs/$name.user/logs/"gx_frame_* "$out/" 2>/dev/null
    rm -rf "$game/runs/$name.user" "$game/runs/$name.cache" "$game/runs/$name.src" "$game/runs/$name.log"
    python3 "$here/summarize.py" "$out/bench.csv" --from "$FROM" --to "$TO" --label "$s" | tee "$out/summary.txt"
    python3 "$here/refs.py" "$out" $REFS ;;
*) echo "usage: scenarios.sh list|run|request|env|summary ..." >&2; exit 1 ;;
esac
