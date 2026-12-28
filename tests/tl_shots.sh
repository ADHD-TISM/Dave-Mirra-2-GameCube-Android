#!/bin/sh
# Reference shots for the transform-and-lighting paths:
#   sh tests/tl_shots.sh cpu|gpu|cmp OUT [ROUTE...]     ROUTE: menu or a level number 0-9
# cmp is the real check: the same frames through both paths (see --tl-compare in gxr.c).
# Scripted input only (no random presses), so two runs see the same screens. Runs one game at a time.
cd "$(dirname "$0")/.." || exit 1
mode=$1 out=$2; shift 2
[ "$mode" = cpu ] && tl=--cpu-tl || tl=
for r in "$@"; do
  if [ "$r" = menu ]; then   # legal, logos, title, main menu, Options, back
    s="1300:START,1310:,1700:DOWN,1708:,1760:DOWN,1768:,1820:DOWN,1828:,1880:DOWN,1888:,1940:A,1950:,2300:B,2310:"
    secs=50 every=120 max=20
  else                        # cheat 8 (all levels), Session, level r, ride with no input
    s="1300:START,1310:"; f=1800
    for k in UP RIGHT DOWN LEFT RIGHT RIGHT UP DOWN LEFT RIGHT UP LEFT RIGHT RIGHT DOWN B DOWN; do s="$s,$f:$k,$((f+8)):"; f=$((f+20)); done
    s="$s,2200:A,2210:,2400:A,2410:,2700:A,2710:,3000:A,3010:"
    f=3060
    for k in $(seq 1 "$r"); do s="$s,$f:RIGHT,$((f+8)):"; f=$((f+16)); done
    s="$s,$((f+40)):A,$((f+50)):,$((f+400)):A,$((f+410)):,$((f+900)):UP,$((f+1200)):"
    secs=90 every=300 max=14
  fi
  d="$out/$r"; mkdir -p "$d"; rm -f "$d"/*.ppm
  cp tests/cardA.raw "$out/card_$r.raw"
  # cmp: replay every EVERY-th frame through both paths in this run (tlc_*_cpu/gpu.ppm + log lines)
  [ "$mode" = cmp ] && sh="--gx-sync --tl-compare $every --shot-max 0" || sh="--shot-every $every --shot-max $max"
  build/dm2gc.exe --image "../Dave Mirra Freestyle BMX 2 (USA).iso" --volume 0 --reset-exits $tl --perf \
    --card "$out/card_$r.raw" --seconds "$secs" --pad-script "$s" --shot "$d" $sh \
    > "$out/$r.log" 2>&1
  echo "$mode $r: exit $? problems $(grep -c "FATAL\|HANG\|shader error\|link error" "$out/$r.log")"
  rm -f "$out/card_$r.raw"
done
