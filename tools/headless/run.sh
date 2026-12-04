#!/bin/bash
# run.sh <name> <seconds> [env...]: the Linux build, headless (software GPU), for that long.
# Log in $R2_GAME/runs/<name>.log; the user folder is a fresh copy of $R2_USER (default "user").
#   R2_GAME  folder with rs.iso, the user folders and runs/ (default ~/game)
#   R2_EXE   the build (default ~/bl/red_three)
#   R2_LP_THREADS  llvmpipe's thread count (0: single-threaded, a fallback if the software GPU hangs)
# Automated runs ignore settings.ini: they play at 4:3 unless told otherwise, e.g. R2_SET="aspect=1"
# for 16:9 (frame dumps then also write gx_frame_<n>_screen.png, the picture as the screen shows it),
# or R2_ASPECT=<w/h> for any display shape, e.g. R2_ASPECT=1.896 (a 4096x2160 display).
name=$1; secs=$2; shift 2
game=${R2_GAME:-$HOME/game}; exe=${R2_EXE:-$HOME/bl/red_three}
cd "$game" || exit 1
mkdir -p runs; rm -rf "runs/$name.user"; cp -r "${R2_USER:-user}" "runs/$name.user"
lp=(); [ -n "$R2_LP_THREADS" ] && lp=(LP_NUM_THREADS=$R2_LP_THREADS)
# Shaders are not precompiled: with the software GPU, compiling the whole shared shader cache
# (2685 shaders by November 27) grew the process past 6 GB during boot and the machine's memory
# limit killed it without a word in the log. They compile as the game meets them instead.
# Each run also gets its own empty shader cache (R2_CACHE_DIR, unless one is given): with the
# shared build cache, its ~2700 cached shaders still compiled in the background and a run grew
# to 5.6 GB by ~100 s; with a fresh cache a run stays near 1.7 GB.
args=(); set_seen=0
for a in "$@"; do
  case "$a" in R2_SET=*) a="$a;precompile_shaders=0"; set_seen=1 ;; esac
  args+=("$a")
done
[ $set_seen = 0 ] && args=(R2_SET=precompile_shaders=0 "${args[@]}")
rm -rf "$game/runs/$name.cache"; mkdir -p "$game/runs/$name.cache"
env -i PATH=/usr/bin:/bin HOME="$HOME" RECOMPLAUNCHER_DATA="$game/runs/$name.user" R2_HEADLESS=1 R2_CPU_GPU=1 \
  R2_NO_AUDIO=1 R2_LOG_STDERR=1 SDL_VIDEO_DRIVER=dummy SDL_AUDIO_DRIVER=dummy R2_CACHE_DIR="$game/runs/$name.cache/" \
  "${lp[@]}" "${args[@]}" \
  timeout -s INT "$secs" "$exe" --disc "$game/rs.iso" --no-launcher > "runs/$name.log" 2>&1
echo "exit $?"
