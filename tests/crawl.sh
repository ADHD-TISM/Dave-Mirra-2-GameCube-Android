#!/bin/sh
# Random-input crawls: sh tests/crawl.sh SECONDS SEED [SEED...]
# MENU=N picks main-menu item N (0 Proquest .. 5 Cool Stuff) before the random input starts.
# Each seed runs on its own copy of tests/cardA.raw (formatted, with a save); logs go to
# tests/crawl_SEED.log; a summary line per seed is printed at the end.
cd "$(dirname "$0")/.." || exit 1
secs=$1; shift
script="1300:START,1310:"; f=1800
for k in $(seq 1 "${MENU:-0}"); do script="$script,$f:DOWN,$((f+10)):"; f=$((f+30)); done
[ "${MENU:-0}" -gt 0 ] && script="$script,$((f+20)):A,$((f+30)):"
from=$((f+100))
for seed in "$@"; do
  cp tests/cardA.raw "tests/card_$seed.raw"
  build/dm2gc.exe --image "../Dave Mirra Freestyle BMX 2 (USA).iso" --volume 0 --reset-exits \
    --card "tests/card_$seed.raw" --seconds "$secs" --pad-script "$script" \
    --pad-random "$seed:$from" > "tests/crawl_$seed.log" 2>&1 &
done
wait
for seed in "$@"; do
  log="tests/crawl_$seed.log"
  bad=$(grep -c "FATAL\|HANG\|unknown command\|shader error\|link error\|ax: unknown\|card: unknown\|unknown sample" "$log")
  last=$(grep "watchdog:\|FATAL\|HANG\|OSResetSystem" "$log" | head -1)
  echo "seed $seed: problems $bad | $last"
  rm -f "tests/card_$seed.raw"
done
