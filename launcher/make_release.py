"""Assemble the launcher's install folder: what RecompLauncher unpacks as {install}.

usage: python -I launcher/make_release.py OUT PYTHON_EMBED_ZIP

OUT gets recomplauncher.json at its root, launcher/, runtime/, the recompiler, the Android sources
libgame.so is linked with, and python/ (the pinned embedded Python, its python.exe also as
"Dave Mirra 2 GC.exe"), and the phone app as android/Dave Mirra 2 GC.apk (no game code in it: Install on phone
puts it on the phone). Never anything made from a disc (gen/, disc/, build/, packs).
The compiler and SDL3 are not in it: prepare --accept-downloads fetches them on the player's PC.
"""
import hashlib
import io
import os
import shutil
import sys
import zipfile

PROJECT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FILES = ["extra.txt", "tools/recomp_ppc.py", "tools/ppcdis.py",
         "launcher/dm2gclauncher.py", "launcher/test_launcher.py", "launcher/make_release.py",
         "android/jni.c", "android/video_android.c", "android/audio_android.c", "android/perf_android.c"]
DIRS = {"runtime": (".c", ".h")}
DISC_MADE = ("gen", "disc", "build", "memcard", "shots")
PY_NAME = "python-3.12.8-embed-amd64.zip"     # https://www.python.org/ftp/python/3.12.8/
PY_SHA256 = "8d3f33be9eb810f23c102f08475af2854e50484b8e4e06275e937be61ce3d2fb"
PROGRAM = "Dave Mirra 2 GC.exe"               # the manifest's start/prepare program, in python/
LAUNCHER = "Dave Mirra 2 GC Launcher.exe"     # the Windows launcher, for players without RecompLauncher
SOURCE_URL = "https://github.com/ADHD-TISM/Dave-Mirra-2-GameCube-Android"


def main(out, pyzip):
    out = os.path.abspath(out)
    if os.path.exists(out) and os.listdir(out):
        raise SystemExit("%s is not empty" % out)
    with open(pyzip, "rb") as f:
        pybytes = f.read()               # checked and unpacked from the same bytes
    if hashlib.sha256(pybytes).hexdigest() != PY_SHA256:
        raise SystemExit("%s is not %s" % (pyzip, PY_NAME))
    exe = os.path.join(PROJECT, "build", "launcher", LAUNCHER)
    if not os.path.isfile(exe):          # checked before anything is written
        raise SystemExit("build the launcher first: sh launcher/pc/build.sh")
    apk = os.path.join(PROJECT, "build", "android", "dm2gc.apk")   # never dm2gc-debug.apk
    if not os.path.isfile(apk):
        raise SystemExit("build the phone app first: sh android/build.sh arm64-v8a")
    # every build.sh run rewrites libdm2gc.so before signing: a newer one means a later (DEBUG=1) build left dm2gc.apk old
    so = os.path.join(PROJECT, "build", "android", "arm64-v8a", "libdm2gc.so")
    if os.path.isfile(so) and os.path.getmtime(so) > os.path.getmtime(apk):
        raise SystemExit("dm2gc.apk is older than the last Android build: run sh android/build.sh arm64-v8a, then this again")
    names = list(FILES)
    for d, exts in DIRS.items():
        names += ["%s/%s" % (d, n) for n in sorted(os.listdir(os.path.join(PROJECT, d))) if n.endswith(exts)]
    for n in names:
        if n.split("/")[0] in DISC_MADE:
            raise SystemExit("refusing %s: made from a disc" % n)
        dst = os.path.join(out, *n.split("/"))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(os.path.join(PROJECT, *n.split("/")), dst)
    shutil.copyfile(os.path.join(PROJECT, "launcher", "recomplauncher.json"), os.path.join(out, "recomplauncher.json"))
    py = os.path.join(out, "python")
    with zipfile.ZipFile(io.BytesIO(pybytes)) as z:
        z.extractall(py)                 # the pinned python.org zip: flat, checked above
    shutil.copyfile(os.path.join(py, "python.exe"), os.path.join(py, PROGRAM))
    # the Windows launcher (sh launcher/pc/build.sh) at the root, its font and the licences beside the script
    shutil.copyfile(exe, os.path.join(out, LAUNCHER))
    shutil.copyfile(apk, os.path.join(out, "android", "Dave Mirra 2 GC.apk"))   # dm2gclauncher.py APK_NAMES
    pc = os.path.join(PROJECT, "launcher", "pc")
    for src, name in (("Roboto-Medium.ttf", "Roboto-Medium.ttf"), ("LICENSE-Roboto.txt", "LICENSE-Roboto.txt"),
                      (os.path.join("imgui", "LICENSE.txt"), "LICENSE-imgui.txt")):
        shutil.copyfile(os.path.join(pc, src), os.path.join(out, "launcher", name))
    # GPL-3.0: the licence and where the source is travel with the binaries
    shutil.copyfile(os.path.join(PROJECT, "LICENSE"), os.path.join(out, "LICENSE.txt"))
    with open(os.path.join(out, "SOURCE.txt"), "w") as f:
        f.write("Source code (GPL-3.0): %s\n" % SOURCE_URL)
    print("wrote %d files, python/ and %s to %s" % (len(names) + 1, LAUNCHER, out))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__.strip())
    main(sys.argv[1], sys.argv[2])
