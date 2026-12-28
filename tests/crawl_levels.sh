#!/bin/sh
# Ride every level with random input: sh tests/crawl_levels.sh SECONDS LEVEL [LEVEL...]
# LEVEL 0-9 = presses of Right at Session's level select. Uses the game's cheat 8 at the main
# menu (Up Right Down Left Right Right Up Down Left Right Up Left Right Right Down B; B is the
# cheat sniffer's Fire2), which sets every rider's level progress; then Down to Session.
cd "$(dirname "$0")/.." || exit 1
secs=$1; shift
for lv in "$@"; do
  s="1300:START,1310:"; f=1800
  for k in UP RIGHT DOWN LEFT RIGHT RIGHT UP DOWN LEFT RIGHT UP LEFT RIGHT RIGHT DOWN B DOWN; do s="$s,$f:$k,$((f+8)):"; f=$((f+20)); done
  s="$s,2200:A,2210:,2400:A,2410:,2700:A,2710:,3000:A,3010:"
  f=3060
  for k in $(seq 1 "$lv"); do s="$s,$f:RIGHT,$((f+8)):"; f=$((f+16)); done
  s="$s,$((f+40)):A,$((f+50)):,$((f+400)):A,$((f+410)):"
  cp tests/cardA.raw "tests/card_l$lv.raw"; mkdir -p "tests/shots/l$lv"
  build/dm2gc.exe --image "../Dave Mirra Freestyle BMX 2 (USA).iso" --volume 0 --reset-exits \
    --card "tests/card_l$lv.raw" --seconds "$secs" --pad-script "$s" --shot "tests/shots/l$lv" --shot-every 700 --shot-max 8 \
    --pad-random "$((lv + 900)):$((f + 700))" > "tests/level_$lv.log" 2>&1 &
done
wait
for lv in "$@"; do
  log="tests/level_$lv.log"
  bad=$(grep -c "FATAL\|HANG\|unknown command\|shader error\|link error\|ax: unknown\|card: unknown\|unknown sample\|gxr: game uses\|mem: EFB" "$log")
  last=$(grep "watchdog:\|FATAL\|HANG\|OSResetSystem" "$log" | head -1)
  echo "level $lv: problems $bad | $last"
  rm -f "tests/card_l$lv.raw"
done
