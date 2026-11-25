#!/bin/bash
# mission.sh <name> <secs> [mission] [env...]: a memory card with these missions unlocked (R2_USER, default user2), from boot straight into a mission.
# Missions on the card's mission select, by RIGHT presses from where it opens:
#   dantooine  (Defiance on Dantooine, 0)   destrillion (Deception at Destrillion, 1)
#   dubrillion (Guns of Dubrillion, 2; the default)
# Timings (software GPU): mission select ~100 s; Dubrillion's launch cutscene ~102-153 s,
# Destrillion's ~160-169 s. Hold B through a cutscene: add ",3900:B*2500" via R2_INPUT_EXTRA.
# The menu drops presses while its carousel turns, so presses are spaced 250 frames apart.

name=$1; secs=$2; shift 2
mission=${1:-dubrillion}
case "$mission" in
    dantooine) steps="" ; shift ;;
    destrillion) steps="2400:RIGHT*6," ; shift ;;
    dubrillion) steps="2350:RIGHT*6,2450:RIGHT*6," ; shift ;;
    *=*) steps="2350:RIGHT*6,2450:RIGHT*6," ;;  # (no mission given: the first env setting)
    *) echo "unknown mission $mission" >&2; exit 1 ;;
esac
R2_USER=${R2_USER:-user2} "$(dirname "$0")/run.sh" "$name" "$secs" "$@" R2_DETERMINISTIC=1 \
  R2_INPUT="1130:A*4,1500:A*4,1800:A*4,${steps}2650:A*4,2950:A*4,3250:A*4,3550:A*4${R2_INPUT_EXTRA}"
