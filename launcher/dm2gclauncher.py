"""Dave Mirra Freestyle BMX 2 (GameCube, GBXE51) - launcher: builds the game from the player's own disc and starts it.

usage (python -I launcher/dm2gclauncher.py ...):
  prepare --root DATA --disc IMAGE.iso [--accept-downloads | --toolchain DIR] [--ndk DIR] [--android-pack]
  run     --root DATA --disc IMAGE.iso [-- game arguments...]
  android-pack --root DATA --disc IMAGE.iso [--accept-downloads | --ndk DIR]
  status  --root DATA --disc IMAGE.iso
  install-phone --root DATA [--accept-downloads | --adb ADB]

DATA holds everything made from the disc (build/, game/) plus the memory card and last-run.log.
Nothing made from the disc is ever written into the project folder.

Exit codes: 0 ok, 1 error (see the message / last-run.log), 3 wrong or missing disc, 4 not prepared
(install-phone: no game pack made yet).

The compiler: with --accept-downloads, the pinned llvm-mingw and SDL3 from GitHub, kept in DATA/tools
(SDL3.dll goes beside the game), and for the Android game pack the pinned Android NDK r30 from Google, its
compiler only (DATA/tools/ndk). --toolchain DIR uses a local llvm-mingw with static SDL3 in DIR/deps instead.
install-phone installs the app on a phone plugged in by USB (USB debugging on) and copies the game pack into the
app's folder; the app imports it when it starts. adb: with --accept-downloads, Google's platform-tools, kept in
DATA/tools/platform-tools.
"""
import concurrent.futures
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import time
import urllib.request
import zipfile

PROJECT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAME_ID = b"GBXE51"
DUMP_SIZE = 1459978240          # the USA disc as dumped (GameCube discs have one size)
PACK_ABI = 1                    # raise when libdm2gc.so and libgame.so stop matching
DEFAULT_NDK = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Android", "Sdk", "ndk")
PACK_NAME = "Dave Mirra 2 GC - Android game pack.zip"

# Build tools, pinned and checked (the digests GitHub publishes for these assets).
LLVM_NAME = "llvm-mingw-20261104-ucrt-x86_64"
LLVM_URL = "https://github.com/mstorsjo/llvm-mingw/releases/download/20261104/%s.zip" % LLVM_NAME
LLVM_SHA256 = "552191b5754c49a5a20723276a6fc56541ea1922c4c50b7b669022333fc1b40f"
LLVM_SKIP = ("aarch64-w64-mingw32", "armv7-w64-mingw32", "arm64ec-w64-mingw32", "i686-w64-mingw32")
SDL_NAME = "SDL3-devel-3.4.10-mingw"
SDL_URL = "https://github.com/libsdl-org/SDL/releases/download/release-3.4.10/%s.zip" % SDL_NAME
SDL_SHA256 = "5b2bc8589974391e7b3fa4d1bca6c4e09657254afeea57bb4dbe239932188695"
SDL_PART = "SDL3-3.4.10/x86_64-w64-mingw32/"      # the 64-bit build inside the zip
# The Android NDK r30 (ndk;30.0.16248370), from Google: the same compiler android/build.sh uses.
# Google publishes SHA-1 9bf167a1985fa7d4a036186b78f702eab9179408 for it; the SHA-256 below is of that checked file.
NDK_NAME = "android-ndk-r30"
NDK_URL = "https://dl.google.com/android/repository/%s-windows.zip" % NDK_NAME
NDK_SHA256 = "b830098aaf18b67a42eb831c404e15e5f2990a474f054ac145b0bc957ac6d729"
NDK_KEEP = ("source.properties", "toolchains/llvm/prebuilt/windows-x86_64/")   # only the compiler and its sysroot
# adb from Google's platform-tools r37.0.3 (the stable channel). Google publishes SHA-1
# 7fea85bc18d0480bc81d3603952d666f49496e5a for it; the SHA-256 below is of that checked file.
ADB_URL = "https://dl.google.com/android/repository/platform-tools_r37.0.3-win.zip"
ADB_SHA256 = "89d108360a3bf2924d3bea837239edaccc22fd6ff5befd3787c4348a9fe4f09d"
ADB_KEEP = ("adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll", "NOTICE.txt", "source.properties")
APP_ID = "dm2gc.app"
APK_NAMES = (("android", "Dave Mirra 2 GC.apk"), ("build", "android", "dm2gc.apk"))   # in a release, else a dev build
PHONE_DIR = "/sdcard/Android/data/%s/files" % APP_ID
PHONE_PACK = "pack-from-pc.zip"                 # GameActivity.PC_PACK


class Fail(Exception):
    def __init__(self, msg, code=1):
        super().__init__(msg)
        self.code = code


def log(msg):
    print(msg, flush=True)


# ---------- disc ----------

def check_disc(path):
    """The disc's id and size, or Fail(code 3)."""
    if not path or not os.path.isfile(path):
        raise Fail("the disc image is missing: %s" % path, 3)
    with open(path, "rb") as f:
        head = f.read(0x440)
    if len(head) < 0x440 or head[:6] != GAME_ID:
        raise Fail("not the USA Dave Mirra Freestyle BMX 2 disc (GBXE51): %s" % path, 3)
    size = os.path.getsize(path)
    if size != DUMP_SIZE:
        raise Fail("the disc image has %d bytes, a full dump has %d: dump it again" % (size, DUMP_SIZE), 3)
    return head


def read_dol(path):
    """main.dol from the disc: header at the boot.bin offset, size from its 18 sections."""
    size = os.path.getsize(path)
    with open(path, "rb") as f:
        f.seek(0x420)
        dol_off = struct.unpack(">I", f.read(4))[0]
        if dol_off < 0x2440 or dol_off + 0x100 > size:   # main.dol comes after the disc header and apploader
            raise Fail("the disc image has no main.dol where its header says: dump it again", 3)
        f.seek(dol_off)
        hdr = f.read(0x100)
        offs = struct.unpack(">18I", hdr[0:72])
        sizes = struct.unpack(">18I", hdr[0x90:0xD8])
        end = max([0x100] + [o + s for o, s in zip(offs, sizes) if s])
        if dol_off + end > size or end > 0x1000000 or any(s and o < 0x100 for o, s in zip(offs, sizes)):
            raise Fail("the disc image ends inside main.dol: dump it again", 3)
        f.seek(dol_off)
        dol = f.read(end)
    if len(dol) != end:
        raise Fail("the disc image ends inside main.dol: dump it again", 3)
    return dol


# ---------- build ----------

class Paths:
    def __init__(self, root, toolchain=None, ndk=None):
        self.root = os.path.abspath(root)
        self.build = os.path.join(self.root, "build")
        self.gen = os.path.join(self.build, "gen")
        self.obj = os.path.join(self.build, "obj")
        self.game = os.path.join(self.root, "game")
        self.exe = os.path.join(self.game, "dm2gc.exe")
        self.done = os.path.join(self.game, "prepared")
        self.card = os.path.join(self.root, "MemoryCardA.raw")
        self.runlog = os.path.join(self.root, "last-run.log")
        self.tools = os.path.join(self.root, "tools")
        self.toolchain = toolchain or os.path.join(self.tools, "llvm-mingw")
        self.clang = os.path.join(self.toolchain, "bin", "clang.exe" if os.name == "nt" else "clang")
        # SDL3: static in a local toolchain's deps/, else the downloaded DLL build
        self.sdl = os.path.join(toolchain, "deps") if toolchain else os.path.join(self.tools, "sdl3")
        self.ndk = ndk


def files_hash(paths):
    h = hashlib.sha256()
    for p in sorted(paths):
        h.update(os.path.relpath(p, PROJECT).replace("\\", "/").encode() + b"\0")
        with open(p, "rb") as f:
            h.update(f.read())
    return h.hexdigest()[:16]


def listdir(d, ext):
    return [os.path.join(d, n) for n in sorted(os.listdir(d)) if n.endswith(ext)]


def source_key(dol):
    """Changes when the disc's code, the recompiler or the runtime changes."""
    rt = os.path.join(PROJECT, "runtime")
    tools = [os.path.join(PROJECT, "tools", n) for n in ("recomp_ppc.py", "ppcdis.py")]
    extra = os.path.join(PROJECT, "extra.txt")
    me = os.path.abspath(__file__)       # the build flags live here
    return hashlib.sha256(dol).hexdigest()[:16] + "-" + files_hash(listdir(rt, ".c") + listdir(rt, ".h") + tools + [extra, me])


def run_cmd(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode:
        out = r.stdout.decode("utf-8", "replace")[-4000:]
        raise Fail("%s failed (exit %d):\n%s" % (os.path.basename(cmd[0]), r.returncode, out))


def generate(P, dol):
    """main.dol -> build/gen/*.c (the recompiler), only when the DOL or the recompiler changed."""
    os.makedirs(P.build, exist_ok=True)
    key = hashlib.sha256(dol).hexdigest()[:16] + "-" + files_hash(
        [os.path.join(PROJECT, "tools", n) for n in ("recomp_ppc.py", "ppcdis.py")] + [os.path.join(PROJECT, "extra.txt")])
    stamp = os.path.join(P.gen, "launcher-key.txt")
    if os.path.isfile(stamp) and open(stamp).read() == key:
        return
    if os.path.isfile(stamp):
        os.remove(stamp)                 # an interrupted run must not leave the old key beside new files
    dolp = os.path.join(P.build, "main.dol")
    with open(dolp, "wb") as f:
        f.write(dol)
    log("translating the game's code (about a minute)")
    run_cmd([sys.executable, "-I", os.path.join(PROJECT, "tools", "recomp_ppc.py"), dolp, P.gen,
             "--extra", os.path.join(PROJECT, "extra.txt")])
    with open(stamp, "w") as f:
        f.write(key)


def compile_many(jobs):
    """jobs: [(cmd without -o, out)]: build the missing outs in parallel; each appears only when complete."""
    def one(cmd, out):
        run_cmd(cmd + ["-o", out + ".tmp"])
        os.replace(out + ".tmp", out)
    todo = [(c, o) for c, o in jobs if not os.path.isfile(o)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        for fut in [ex.submit(one, c, o) for c, o in todo]:
            fut.result()


def tool_tag(cc, *extra):
    """Names objects by compiler, flags and the runtime headers, so none is reused across a change of any."""
    rt = os.path.join(PROJECT, "runtime")
    pin = os.path.join(os.path.dirname(os.path.dirname(cc)), "pin.txt")   # a downloaded compiler's version
    pin = open(pin).read() if os.path.isfile(pin) else ""
    return hashlib.sha256(("%s|%s|%s|%s" % (os.path.abspath(cc), os.path.getsize(cc), pin, "|".join(extra))).encode()
                          + files_hash(listdir(rt, ".h")).encode()).hexdigest()[:10]


def build_pc(P):
    """build/gen + runtime -> game/dm2gc.exe (same flags as the project's build.sh)."""
    if not os.path.isfile(P.clang):
        raise Fail("the build tools are not downloaded yet: set the game up again with the download option ticked")
    deps = P.sdl
    static = os.path.isfile(os.path.join(deps, "lib", "libSDL3.a"))
    os.makedirs(P.obj, exist_ok=True)
    flags = ["-O1", "-w", "-I" + os.path.join(PROJECT, "runtime"), "-I" + P.gen]
    tag = tool_tag(P.clang, *flags)
    jobs = []
    for c in listdir(P.gen, ".c"):
        # objects are named by the source's content: a regenerated file gets a new object
        h = hashlib.sha256(open(c, "rb").read()).hexdigest()[:12]
        jobs.append(([P.clang] + flags + ["-c", c], os.path.join(P.obj, "%s.%s.%s.o" % (os.path.basename(c)[:-2], tag, h))))
    log("compiling the game (%d files)" % len(jobs))
    compile_many(jobs)
    objs = [o for _, o in jobs]
    os.makedirs(P.game, exist_ok=True)
    tmp = P.exe + ".new"
    run_cmd([P.clang] + flags + ["-O2"] + listdir(os.path.join(PROJECT, "runtime"), ".c") + objs +
            ["-o", tmp, "-static", "-I" + os.path.join(deps, "include"), "-L" + os.path.join(deps, "lib"),
             "-lSDL3" if static else os.path.join(deps, "lib", "libSDL3.dll.a"), "-lpthread", "-lm", "-lkernel32", "-luser32", "-lgdi32", "-lwinmm", "-limm32", "-lole32",
             "-loleaut32", "-lversion", "-luuid", "-ladvapi32", "-lsetupapi", "-lshell32", "-ldinput8"])
    if os.path.isfile(P.done):
        os.remove(P.done)                # the old stamp must not describe the new exe if we stop here
    os.replace(tmp, P.exe)
    for o in os.listdir(P.obj):          # objects of older generations
        if os.path.join(P.obj, o) not in objs:
            os.remove(os.path.join(P.obj, o))


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def fetch(url, dest, sha256, label):
    """url -> dest through a .part file; a wrong checksum is never kept. An already-checked dest is reused."""
    if os.path.isfile(dest) and sha256_file(dest) == sha256:
        return
    part = dest + ".part"
    last = None
    for attempt in range(3):
        try:
            h = hashlib.sha256()
            req = urllib.request.Request(url, headers={"User-Agent": "dm2gc-launcher"})
            with urllib.request.urlopen(req, timeout=30) as r, open(part, "wb") as f:
                total, got, shown = int(r.headers.get("Content-Length") or 0), 0, -1
                for b in iter(lambda: r.read(1 << 18), b""):
                    f.write(b)
                    h.update(b)
                    got += len(b)
                    if total and got * 10 // total != shown:
                        shown = got * 10 // total
                        log("  %s: %d%% of %.0f MB" % (label, shown * 10, total / 1e6))
            if h.hexdigest() != sha256:
                os.remove(part)
                raise Fail("the %s download failed its checksum (damaged or not the expected file)" % label)
            os.replace(part, dest)
            return
        except OSError as e:             # URLError and timeouts are OSErrors
            last = e
            log("  %s: %s%s" % (label, e, ", trying again" if attempt < 2 else ""))
            time.sleep(2)
    raise Fail("could not download the %s: %s. Check the internet connection." % (label, last))


def unzip(zp, dest, prefix, skip=(), keep=None):
    """The members under prefix (a folder in the zip, dropped from the names) -> a fresh dest, then dest is swapped in.
    skip: first folders left out; keep: if given, only names starting with one of these. Refuses a member that would
    land outside dest."""
    tmp = dest + ".tmp"
    shutil.rmtree(tmp, ignore_errors=True)
    base = os.path.realpath(tmp)
    with zipfile.ZipFile(zp) as z:
        for info in z.infolist():
            if not info.filename.startswith(prefix) or info.is_dir():
                continue
            parts = [p for p in info.filename[len(prefix):].split("/") if p]
            if not parts or parts[0] in skip or (keep and not "/".join(parts).startswith(keep)):
                continue
            out = os.path.realpath(os.path.join(base, *parts))
            if os.path.commonpath([out, base]) != base or ".." in parts:
                raise Fail("the download has a file outside its folder: %s" % info.filename)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with z.open(info) as src, open(out, "wb") as dst:
                shutil.copyfileobj(src, dst, 1 << 20)
    shutil.rmtree(dest, ignore_errors=True)
    os.replace(tmp, dest)


def install_tools(P):
    """llvm-mingw and SDL3 into DATA/tools, once (prepare --accept-downloads). About 200 MB."""
    # shortcut: two setups of one DATA folder at once share the .tmp folders; the launcher runs one at a time
    dl = os.path.join(P.tools, "dl")
    os.makedirs(dl, exist_ok=True)
    llvm, sdl = os.path.join(P.tools, "llvm-mingw"), os.path.join(P.tools, "sdl3")
    for name, url, sha, dest, prefix, skip, label, size in (
            (LLVM_NAME, LLVM_URL, LLVM_SHA256, llvm, LLVM_NAME + "/", LLVM_SKIP, "the C compiler, llvm-mingw", "190 MB"),
            (SDL_NAME, SDL_URL, SDL_SHA256, sdl, SDL_PART, (), "SDL3, for the window, sound and gamepads", "5 MB")):
        stamp = os.path.join(dest, "pin.txt")    # a new pin in a new release replaces the old tools
        need = [os.path.join(llvm, "bin", "clang.exe")] if dest == llvm else \
            [os.path.join(sdl, *p) for p in (("bin", "SDL3.dll"), ("lib", "libSDL3.dll.a"), ("include", "SDL3", "SDL.h"))]
        if os.path.isfile(stamp) and open(stamp).read() == sha and all(os.path.isfile(f) for f in need):
            continue
        z = os.path.join(dl, name + ".zip")
        log("downloading %s (about %s)" % (label, size))
        fetch(url, z, sha, label.split(",")[0].replace("the ", ""))
        unzip(z, dest, prefix, skip)
        with open(stamp, "w") as f:
            f.write(sha)
        os.remove(z)
    for f in (os.path.join(llvm, "bin", "clang.exe"), os.path.join(sdl, "bin", "SDL3.dll"),
              os.path.join(sdl, "lib", "libSDL3.dll.a"), os.path.join(sdl, "include", "SDL3", "SDL.h")):
        if not os.path.isfile(f):
            raise Fail("the build tools did not unpack correctly (no %s): delete %s and set up again" % (f, P.tools))


def install_ndk(P):
    """The Android NDK's compiler into DATA/tools/ndk, once (android-pack --accept-downloads). About 730 MB.
    Downloading it means accepting Google's Android SDK License Agreement: the launchers say so before asking."""
    if os.name != "nt":                  # the pinned zip is the Windows one
        raise Fail("the Android NDK download is for Windows: give --ndk DIR with your own NDK")
    dl, ndk = os.path.join(P.tools, "dl"), os.path.join(P.tools, "ndk")
    os.makedirs(dl, exist_ok=True)
    cc = os.path.join(ndk, *NDK_KEEP[1].split("/"), "bin", "clang.exe")
    stamp = os.path.join(ndk, "pin.txt")
    if not (os.path.isfile(stamp) and open(stamp).read() == NDK_SHA256 and os.path.isfile(cc)
            and os.path.isfile(os.path.join(ndk, "source.properties"))):
        z = os.path.join(dl, NDK_NAME + ".zip")
        log("downloading the Android NDK from Google (about 730 MB)")
        fetch(NDK_URL, z, NDK_SHA256, "Android NDK")
        log("unpacking the Android NDK's compiler")
        unzip(z, ndk, NDK_NAME + "/", keep=NDK_KEEP)
        with open(stamp, "w") as f:
            f.write(NDK_SHA256)
        os.remove(z)
    if not os.path.isfile(cc):
        raise Fail("the Android NDK did not unpack correctly: delete %s and try again" % ndk)
    P.ndk = ndk


def place_sdl(P):
    """At every prepare: the game loads SDL3.dll from its own folder (a dynamic build only), so a lost one comes back."""
    src = os.path.join(P.sdl, "bin", "SDL3.dll")
    if os.path.isfile(os.path.join(P.sdl, "lib", "libSDL3.a")):
        return
    dst = os.path.join(P.game, "SDL3.dll")
    if not os.path.isfile(src):
        if os.path.isfile(dst):
            return
        raise Fail("SDL3.dll is missing: set the game up again with the download option ticked")
    if not (os.path.isfile(dst) and sha256_file(dst) == sha256_file(src)):
        shutil.copyfile(src, dst + ".new")
        os.replace(dst + ".new", dst)


def pc_key(P, dol):
    return source_key(dol) + "|" + (tool_tag(P.clang) if os.path.isfile(P.clang) else "")


def prepared_ok(P, key):
    """prepare compares the whole key; run and status give only the source part (any toolchain will do)."""
    if not (os.path.isfile(P.exe) and os.path.isfile(P.done)):
        return False
    done = open(P.done).read()
    return done == key if "|" in key else done.split("|")[0] == key


def guard_disc(P, disc):
    """The disc must never be a file the launcher writes: refuse one inside DATA, or one with a second name
    (a hard link), which could be any of the files written there."""
    real, root = os.path.normcase(os.path.realpath(disc)), os.path.normcase(os.path.realpath(P.root))
    try:
        inside = os.path.commonpath([real, root]) == root
    except ValueError:                   # another drive
        inside = False
    if inside:
        raise Fail("the disc image is inside the game's data folder: keep it elsewhere and pick it again", 3)
    if os.stat(disc).st_nlink > 1:
        raise Fail("the disc image is a hard link: copy it to a plain file and pick that", 3)
    # The launcher writes and deletes only in these folders: each must be a real folder, not a link to elsewhere.
    out = os.path.join(P.build, "android")
    tools = [P.tools] + [os.path.join(P.tools, n) for n in ("dl", "llvm-mingw", "sdl3", "ndk", "llvm-mingw.tmp", "sdl3.tmp", "ndk.tmp")]
    for d in [P.build, P.gen, P.obj, out, os.path.join(out, "robj"), os.path.join(out, "gobj"), P.game] + tools:
        if os.path.lexists(d) and (os.path.islink(d) or os.path.isjunction(d) or not os.path.isdir(d)):
            raise Fail("%s is a link or a file, not a folder: remove it and set up again" % d, 1)
    # a file link there (symlink or the like) that leads to the disc
    paths = [os.path.join(P.root, n) for n in os.listdir(P.root)]
    for top in (P.build, P.game, os.path.join(P.tools, "dl")):
        for d, dirs, names in os.walk(top):
            dirs[:] = [n for n in dirs if not os.path.isjunction(os.path.join(d, n))]   # walk skips symlinks itself
            paths += [os.path.join(d, n) for n in names]
    for p in paths:
        if same_file(disc, p):
            raise Fail("%s leads to the disc image: remove it" % p, 3)


def prepare(P, disc, pc=True, android=False, downloads=False):
    check_disc(disc)
    guard_disc(P, disc)
    dol = read_dol(disc)
    if pc:
        if downloads and P.toolchain == os.path.join(P.tools, "llvm-mingw"):
            install_tools(P)
        key = pc_key(P, dol)
        if prepared_ok(P, key):
            place_sdl(P)
            log("the game is already built")
        else:
            t = time.time()
            if not os.path.isfile(P.clang):   # before the minute of translating
                raise Fail("the build tools are not downloaded yet: set the game up again with the download option ticked")
            generate(P, dol)
            build_pc(P)
            place_sdl(P)
            with open(P.done, "w") as f:
                f.write(key)
            log("built %s in %.0f s" % (P.exe, time.time() - t))
    if android:
        if downloads and not P.ndk:
            install_ndk(P)
        generate(P, dol)
        android_pack(P, disc)


# ---------- Android game pack ----------

def ndk_clang(P):
    cands = []
    for base in ([P.ndk] if P.ndk else [os.path.join(P.tools, "ndk"), os.environ.get("ANDROID_NDK_HOME", ""), DEFAULT_NDK,
                                         os.path.join(os.path.expanduser("~"), "Android", "Sdk", "ndk")]):
        if base and os.path.isfile(os.path.join(base, "source.properties")):
            cands.append(base)
        elif base and os.path.isdir(base):
            cands += [os.path.join(base, n) for n in sorted(os.listdir(base), reverse=True)]
    for nd in cands:
        cc = os.path.join(nd, "toolchains", "llvm", "prebuilt", "windows-x86_64" if os.name == "nt" else "linux-x86_64",
                          "bin", "clang.exe" if os.name == "nt" else "clang")
        if os.path.isfile(cc):
            return cc
    raise Fail("the Android game file needs the Android NDK (give --ndk DIR)")


def pack_abi_hash():
    """The runtime headers libgame.so is compiled against: the app's libdm2gc.so must come from the same ones."""
    rt = os.path.join(PROJECT, "runtime")
    return files_hash(listdir(rt, ".h"))


def android_pack(P, disc):
    """build/gen -> libgame.so (arm64) against a libdm2gc.so built from this runtime, zipped with the disc image."""
    cc = ndk_clang(P)
    out = os.path.join(P.build, "android")
    robj, gobj = os.path.join(out, "robj"), os.path.join(out, "gobj")
    os.makedirs(robj, exist_ok=True)
    os.makedirs(gobj, exist_ok=True)
    t = ["--target=aarch64-linux-android26"]
    cf = ["-O2", "-fPIC", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv", "-w",
          "-I" + os.path.join(PROJECT, "runtime"), "-I" + P.gen]
    # libdm2gc.so only to link against (the app carries its own copy): the same sources as android/build.sh
    rsrc = [os.path.join(PROJECT, "android", n) for n in ("jni.c", "video_android.c", "audio_android.c", "perf_android.c")]
    rsrc += [c for c in listdir(os.path.join(PROJECT, "runtime"), ".c") if os.path.basename(c) not in ("video.c", "audio.c")]
    for c in listdir(robj, ".o"):
        os.remove(c)
    compile_many([([cc] + t + cf + ["-c", c], os.path.join(robj, os.path.basename(c)[:-2] + ".o")) for c in rsrc])
    rso = os.path.join(out, "libdm2gc.so")
    run_cmd([cc] + t + ["-shared", "-Wl,-soname,libdm2gc.so", "-Wl,-Bsymbolic", "-Wl,-z,max-page-size=16384", "-o", rso] +
            listdir(robj, ".o") + ["-landroid", "-lEGL", "-lGLESv3", "-laaudio", "-llog", "-lm"])
    gsrc = [c for c in listdir(P.gen, ".c") if os.path.basename(c).startswith("ppc_") or os.path.basename(c) == "functable.c"]
    tag = tool_tag(cc, *(t + cf))
    jobs = []
    for c in gsrc:
        h = hashlib.sha256(open(c, "rb").read()).hexdigest()[:12]
        jobs.append(([cc] + t + cf + ["-c", c], os.path.join(gobj, "%s.%s.%s.o" % (os.path.basename(c)[:-2], tag, h))))
    log("compiling the Android game file (%d files)" % len(jobs))
    compile_many(jobs)
    gso = os.path.join(out, "libgame.so")
    run_cmd([cc] + t + ["-shared", "-Wl,-soname,libgame.so", "-Wl,-z,max-page-size=16384", "-o", gso] +
            [o for _, o in jobs] + ["-L" + out, "-ldm2gc", "-lm"])
    for o in os.listdir(gobj):
        if os.path.join(gobj, o) not in [o2 for _, o2 in jobs]:
            os.remove(os.path.join(gobj, o))
    os.makedirs(P.game, exist_ok=True)
    zp = os.path.join(P.game, PACK_NAME)
    tmp = zp + ".new"
    log("writing the Android game pack (copies the disc image, about 1.4 GB)")
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_STORED, allowZip64=True) as z:
        dol = hashlib.sha256(read_dol(disc)).hexdigest()[:16]   # the app checks game.iso against it (Pack.dolHash)
        lib = hashlib.sha256(open(gso, "rb").read()).hexdigest()[:16]   # Pack.sha16: a damaged or swapped libgame.so
        z.writestr("pack.txt", "game=GBXE51\nabi=%d\nruntime=%s\ndol=%s\nlib=%s\n" % (PACK_ABI, pack_abi_hash(), dol, lib))
        z.write(gso, "libgame.so")
        z.write(disc, "game.iso")
    os.replace(tmp, zp)
    log("wrote %s (it holds your game: never share it)" % zp)


# ---------- phone ----------

def install_adb(P):
    """adb from Google's platform-tools into DATA/tools/platform-tools, once (install-phone --accept-downloads). 8 MB.
    Downloading it means accepting Google's Android SDK License Agreement: the launchers say so before asking."""
    if os.name != "nt":
        raise Fail("the adb download is for Windows: give --adb with your own adb")
    dl, dest = os.path.join(P.tools, "dl"), os.path.join(P.tools, "platform-tools")
    adb, stamp = os.path.join(dest, "adb.exe"), os.path.join(dest, "pin.txt")
    for d in (P.tools, dl, dest, dest + ".tmp"):   # as guard_disc: unzip deletes in these, never through a link
        if os.path.lexists(d) and (os.path.islink(d) or os.path.isjunction(d) or not os.path.isdir(d)):
            raise Fail("%s is a link or a file, not a folder: remove it and try again" % d)
    if not (os.path.isfile(stamp) and open(stamp).read() == ADB_SHA256 and
            all(os.path.isfile(os.path.join(dest, n)) for n in ADB_KEEP)):
        os.makedirs(dl, exist_ok=True)
        z = os.path.join(dl, "platform-tools.zip")
        log("downloading adb from Google (about 8 MB)")
        fetch(ADB_URL, z, ADB_SHA256, "adb")
        unzip(z, dest, "platform-tools/", keep=ADB_KEEP)
        with open(stamp, "w") as f:
            f.write(ADB_SHA256)
        os.remove(z)
    return adb


def adb_run(adb, args, what, timeout=120):
    try:
        r = subprocess.run([adb] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise Fail("the phone did not answer (%s). Unplug it, plug it in again and try again." % what)
    out = r.stdout.decode("utf-8", "replace").strip()
    if r.returncode:
        raise Fail("%s failed:\n%s" % (what, out[-1500:]))
    return out


PHONE_HOWTO = ("Plug the phone in with a USB cable. On the phone: Settings > About phone, tap Build number 7 times; "
               "then Settings > System > Developer options, turn on USB debugging. Tap Allow when the phone asks.")


def phone_serial(adb):
    """The one phone on USB. Phones on Wi-Fi adb (and TVs) are left alone."""
    usb, other = [], []
    for line in adb_run(adb, ["devices"], "looking for the phone", 30).splitlines()[1:]:
        if "\t" not in line:
            continue
        serial, state = line.split("\t", 1)
        if ":" in serial or "._adb-tls-connect." in serial or serial.startswith("emulator-"):   # network devices, emulators
            continue
        (usb if state.strip() == "device" else other).append((serial, state.strip()))
    if not usb:
        if any(s == "unauthorized" for _, s in other):
            raise Fail("the phone has not allowed this PC yet: unlock it and tap Allow on the USB debugging question, then try again")
        if other:
            raise Fail("the phone is connected but not ready (%s): unplug it, plug it in again and try again" % other[0][1])
        raise Fail("no phone found. " + PHONE_HOWTO)
    if len(usb) > 1:
        raise Fail("more than one phone is plugged in: leave only the one to install on")
    return usb[0][0]


def install_phone(P, adb, downloads):
    pack = os.path.join(P.game, PACK_NAME)
    if not os.path.isfile(pack):
        raise Fail("no Android game pack yet: make it first", 4)
    apk = next((p for p in (os.path.join(PROJECT, *n) for n in APK_NAMES) if os.path.isfile(p)), None)
    if not apk:
        raise Fail("the phone app (Dave Mirra 2 GC.apk) is missing from the launcher's android folder")
    if not adb:
        adb = install_adb(P) if downloads else os.path.join(P.tools, "platform-tools", "adb.exe")
    if not os.path.isfile(adb):
        raise Fail("adb is not here yet: install on the phone again and allow its download")
    s = ["-s", phone_serial(adb)]
    abi = adb_run(adb, s + ["shell", "getprop", "ro.product.cpu.abi"], "reading the phone's type", 30)
    if abi != "arm64-v8a":
        raise Fail("this phone is not 64-bit ARM (%s): the game pack only runs on those" % abi)
    kind = adb_run(adb, s + ["shell", "getprop", "ro.build.characteristics"], "reading the phone's type", 30)
    if any(k in kind.split(",") for k in ("tv", "watch", "automotive")):
        raise Fail("the device plugged in is a %s, not a phone or tablet: unplug it" % kind)
    # shortcut: /sdcard is the main Android user's; a phone switched to a second user gets the copy where its app never looks
    # shortcut: one install at a time (the launcher runs one job); two at once would share the .part file
    log("installing the app on the phone")
    try:
        out = adb_run(adb, s + ["install", "-r", apk], "installing the app", 300)
    except Fail as e:
        if "UPDATE_INCOMPATIBLE" in str(e):     # the phone's copy was signed with another key: never uninstalled from here
            raise Fail("the phone has a Dave Mirra 2 GC app signed with another key, so it cannot be updated. Uninstall it on "
                       "the phone first, then install again. Uninstalling deletes its saves and game pack: copy the saves first "
                       "if you want to keep them.")
        raise
    if "Success" not in out:
        raise Fail("the app was not installed:\n" + out[-800:])
    # the app makes its folder the first time it starts
    adb_run(adb, s + ["shell", "am", "start", "-W", "-n", APP_ID + "/.GameActivity"], "starting the app", 60)
    adb_run(adb, s + ["shell", "am", "force-stop", APP_ID], "stopping the app", 30)
    # shortcut: no free-space check first; the import needs about 3 GB free (the zip and what it unpacks), adb push says when it runs out
    log("copying the game pack to the phone (1.4 GB, about 2 minutes)")
    adb_run(adb, s + ["push", pack, PHONE_DIR + "/" + PHONE_PACK + ".part"], "copying the game pack", 1800)
    # whole or not at all: the app only imports the final name
    adb_run(adb, s + ["shell", "mv", PHONE_DIR + "/" + PHONE_PACK + ".part", PHONE_DIR + "/" + PHONE_PACK], "copying the game pack", 30)
    adb_run(adb, s + ["shell", "am", "start", "-n", APP_ID + "/.GameActivity"], "starting the app", 60)
    log("installed: the app on the phone is importing the game pack now")


# ---------- play ----------

SETTINGS = {"--volume": 1, "--scale": 1, "--cpu-tl": 0}     # the game arguments the launcher passes on: name -> values after it


def checked_extra(extra):
    out, i = [], 0
    while i < len(extra):
        n = SETTINGS.get(extra[i])
        if n is None or i + n >= len(extra):
            raise Fail("not a launcher setting: %s" % " ".join(extra[i:i + 2]))
        out += extra[i:i + 1 + n]
        i += 1 + n
    return out


def same_file(a, b):
    try:
        return os.path.samefile(a, b)
    except OSError:
        return False


def play(P, disc, extra):
    check_disc(disc)
    if not prepared_ok(P, source_key(read_dol(disc))):
        raise Fail("the game is not built for this disc and version yet: run prepare", 4)
    guard_disc(P, disc)
    if os.name == "nt":
        try:
            (disc + P.card).encode("mbcs", "strict")
        except UnicodeEncodeError:   # shortcut: the runtime opens files with narrow fopen; wide paths would lift this
            raise Fail("the game cannot open a path with these characters yet: move the disc or the game folder", 3)
    # our --image/--card come last: the runtime keeps the last one given
    cmd = [P.exe] + checked_extra(extra) + ["--image", disc, "--card", P.card]
    with open(P.runlog, "wb") as lf:
        r = subprocess.run(cmd, cwd=P.root, stdout=lf, stderr=subprocess.STDOUT)
    return 0 if r.returncode == 0 else 1


# ---------- command line ----------

def parse(argv):
    if not argv or argv[0] not in ("prepare", "run", "android-pack", "status", "install-phone"):
        raise Fail(__doc__.strip())
    a = {"cmd": argv[0], "root": None, "disc": None, "toolchain": None, "ndk": None, "adb": None, "android": False,
         "downloads": False, "extra": []}
    i = 1
    while i < len(argv):
        x = argv[i]
        if x == "--":
            a["extra"] = argv[i + 1:]
            break
        if x in ("--root", "--disc", "--toolchain", "--ndk", "--adb") and i + 1 < len(argv):
            a[x[2:]] = argv[i + 1]
            i += 2
            continue
        if "=" in x and x.split("=", 1)[0] in ("--root", "--disc", "--toolchain", "--ndk", "--adb"):
            k, v = x.split("=", 1)
            a[k[2:]] = v
        elif x == "--android-pack":
            a["android"] = True
        elif x == "--accept-downloads":
            a["downloads"] = True
        else:
            raise Fail("unknown argument: %s" % x)
        i += 1
    if not a["root"]:
        raise Fail("--root DATA is needed")
    return a


def main(argv):
    if sys.version_info < (3, 12):       # os.path.isjunction: the folder checks in guard_disc need it
        print("this launcher needs Python 3.12 or newer", file=sys.stderr)
        return 1
    try:
        a = parse(argv)
        P = Paths(a["root"], a["toolchain"], a["ndk"])
        disc = os.path.abspath(a["disc"]) if a["disc"] else None   # the game runs in DATA: no relative paths
        os.makedirs(P.root, exist_ok=True)
        if a["cmd"] == "prepare":
            prepare(P, disc, pc=True, android=a["android"], downloads=a["downloads"])
        elif a["cmd"] == "android-pack":
            prepare(P, disc, pc=False, android=True, downloads=a["downloads"])
        elif a["cmd"] == "install-phone":
            install_phone(P, a["adb"], a["downloads"])
        elif a["cmd"] == "status":
            check_disc(disc)
            ok = prepared_ok(P, source_key(read_dol(disc)))
            log("ready" if ok else "not built")
            return 0 if ok else 4
        else:
            return play(P, disc, a["extra"])
        return 0
    except Fail as e:
        print(str(e), file=sys.stderr)
        return e.code
    except (OSError, struct.error, zipfile.BadZipFile) as e:
        print("stopped: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
