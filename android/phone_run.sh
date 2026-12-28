#!/bin/sh
# Scripted ride on a connected phone: sh android/phone_run.sh NAME SECONDS [extra args...]
# Needs the debuggable test app: DEBUG=1 sh android/build.sh
# Uses a throwaway card (files/test.raw); log -> build/phone_NAME.txt, screen -> build/phone_NAME.png
cd "$(dirname "$0")/.."; export MSYS_NO_PATHCONV=1
name=$1; secs=$2; shift 2
A="$LOCALAPPDATA/Android/Sdk/platform-tools/adb.exe"; F=/sdcard/Android/data/dm2gc.app/files; W=$(cygpath -m "$PWD")
s="1300:START,1310:"; for f in $(seq 1600 200 3000); do s="$s,$f:A,$((f+10)):"; done; s="$s,3300:UP,4600:"
{ printf -- '--perf\n--card\n%s/test.raw\n--seconds\n%s\n--pad-script\n%s\n' "$F" "$secs" "$s"; for a in "$@"; do echo "$a"; done; } > build/args.txt
"$A" shell am force-stop dm2gc.app; "$A" push "$W/tests/cardA.raw" $F/test.raw >/dev/null; "$A" push "$W/build/args.txt" $F/args.txt >/dev/null
"$A" shell am start -n dm2gc.app/.GameActivity >/dev/null; sleep $((secs - 4))
"$A" exec-out screencap -p > build/phone_$name.png
"$A" shell 'dumpsys display | grep -m1 mActiveRenderFrameRate' 2>/dev/null; sleep 6
"$A" shell cat $F/log.txt > build/phone_$name.txt
grep "fps\|frame ms\|adpf\|FATAL\|HANG\|shader error\|audio:" build/phone_$name.txt | cut -c1-130
