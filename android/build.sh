#!/bin/sh
# Android build: sh android/build.sh [arm64-v8a] [x86_64]   (DEBUG=1 sh android/build.sh ... for a debuggable test build)
#   build/android/<abi>/libdm2gc.so  the app's native part (runtime, no game code)
#   build/android/<abi>/libgame.so   the game code: made from the player's own disc, never published
#   build/android/dm2gc.apk          the app (no game code inside), signed with the release key if present
#   build/android/dm2gc-debug.apk    the same, debuggable (DEBUG=1): never shipped (make_release takes dm2gc.apk)
set -e
cd "$(dirname "$0")/.."
NDK=${NDK:-$HOME/Android/Sdk/ndk/30.0.16248370}
SDK=${SDK:-$LOCALAPPDATA/Android/Sdk}
CC="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
ABIS=${*:-arm64-v8a x86_64}
CF="${XCF} -O2 -fPIC -ffp-contract=off -fno-strict-aliasing -fwrapv -w -Iruntime -Igen"
for abi in $ABIS; do
  case $abi in arm64-v8a) T=aarch64-linux-android26;; x86_64) T=x86_64-linux-android26;; *) echo "unknown ABI $abi"; exit 1;; esac
  O=build/android/$abi; mkdir -p $O/robj $O/gobj
  SRC="android/jni.c android/video_android.c android/audio_android.c android/perf_android.c"
  for f in runtime/*.c; do case $f in runtime/video.c|runtime/audio.c) ;; *) SRC="$SRC $f";; esac; done
  echo $SRC | tr ' ' '\n' | xargs -P 16 -I{} sh -c '"$0" --target='$T' '"$CF"' -c {} -o '$O'/robj/$(basename {} .c).o || exit 255' "$CC"
  # -Bsymbolic: the runtime's calls to its own functions are direct, not through the PLT
  "$CC" --target=$T -shared -Wl,-soname,libdm2gc.so -Wl,-Bsymbolic -Wl,-z,max-page-size=16384 -o $O/libdm2gc.so $O/robj/*.o -landroid -lEGL -lGLESv3 -laaudio -llog -lm
  ls gen/ppc_*.c gen/functable.c | xargs -P 16 -I{} sh -c '
    o='$O'/gobj/$(basename {} .c).o
    if [ ! -f "$o" ] || [ {} -nt "$o" ] || [ runtime/ppc.h -nt "$o" ]; then "$0" --target='$T' '"$CF"' -c {} -o "$o" || exit 255; fi' "$CC"
  "$CC" --target=$T -shared -Wl,-soname,libgame.so -Wl,-z,max-page-size=16384 -o $O/libgame.so $O/gobj/*.o -L$O -ldm2gc -lm
  echo "built $O"
done
# the APK: Java code + libdm2gc.so for each ABI
BT=$SDK/build-tools/36.0.0; JAR=$SDK/platforms/android-37.0/android.jar
JH=${JAVA_HOME:-"/c/Program Files/Android/Android Studio/jbr"}
A=build/android/apk; rm -rf $A; mkdir -p $A/classes $A/gen
# the runtime headers' hash, as the launcher writes it into a game pack's pack.txt: the app takes only matching packs
RT=$(python -I -c "import sys; sys.path.insert(0, 'launcher'); import dm2gclauncher as L; print(L.pack_abi_hash())")
printf 'package dm2gc.app;\nfinal class BuildInfo { static final String RUNTIME = "%s"; private BuildInfo() {} }\n' "$RT" > $A/gen/BuildInfo.java
"$JH/bin/javac" -encoding UTF-8 -nowarn -source 11 -target 11 -classpath "$JAR" -d $A/classes android/app/src/dm2gc/app/*.java $A/gen/BuildInfo.java
"$BT/d8.bat" --min-api 26 --lib "$JAR" --output $A $(find $A/classes -name '*.class')
# players get a non-debuggable app; DEBUG=1 keeps it debuggable (adb test files, phone_run.sh, run-as)
MAN=android/app/AndroidManifest.xml
OUT=build/android/dm2gc-debug.apk
if [ "$DEBUG" != 1 ]; then
  OUT=build/android/dm2gc.apk
  sed 's/ android:debuggable="true"//' $MAN > $A/AndroidManifest.xml; MAN=$A/AndroidManifest.xml
  grep -q debuggable $MAN && { echo "the manifest's debuggable flag was not removed"; exit 1; }
fi
"$BT/aapt2" link -o $A/a.apk --manifest $MAN -I "$JAR"
for abi in $ABIS; do mkdir -p $A/lib/$abi; cp build/android/$abi/libdm2gc.so $A/lib/$abi/; done
( cd $A && python -I -c "
import zipfile, os
z = zipfile.ZipFile('a.apk', 'a', zipfile.ZIP_DEFLATED); z.write('classes.dex')
for a in os.listdir('lib'): z.write('lib/%s/libdm2gc.so' % a)
z.close()" )
"$BT/zipalign" -f -P 16 4 $A/a.apk $A/b.apk
# the release key, kept outside the project (never in git); without it, the debug key, and phones that have the
# release-signed app must uninstall it first (losing its saves and pack) to take this build
KS="$HOME/RecompKeys/dm2gc-release.jks"
if [ -f "$KS" ]; then
  "$BT/apksigner.bat" sign --ks "$(cygpath -w "$KS")" --ks-key-alias dm2gc --ks-pass "file:$(cygpath -w "${KS%.jks}.pass")" \
    --out $OUT $A/b.apk
else
  echo "warning: no $KS, signing with the debug key"
  "$BT/apksigner.bat" sign --ks "$HOME/.android/debug.keystore" --ks-pass pass:android --out $OUT $A/b.apk
fi
echo "built $OUT"
