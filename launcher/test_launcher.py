"""Self-check of dm2gclauncher without the game: python -I launcher/test_launcher.py"""
import json
import os
import shutil
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dm2gclauncher as L  # noqa: E402

L.DUMP_SIZE = 0x4000            # small stand-in discs instead of 1.4 GB files
d = tempfile.mkdtemp()
root = os.path.join(d, "data")


def disc(name, gid, size, dol=None):
    p = os.path.join(d, name)
    with open(p, "wb") as f:
        head = bytearray(0x440)
        head[:6] = gid
        if dol:
            struct.pack_into(">I", head, 0x420, 0x3000)
        f.write(head)
        if dol:
            f.seek(0x3000)
            f.write(dol)
        f.truncate(size)
    return p


assert L.main(["run", "--root", root, "--disc", os.path.join(d, "none.iso")]) == 3, "missing disc"
assert L.main(["run", "--root", root, "--disc", disc("w.iso", b"GALE01", L.DUMP_SIZE)]) == 3, "wrong game"
assert L.main(["run", "--root", root, "--disc", disc("s.iso", b"GBXE51", 4096)]) == 3, "short dump"
# a DOL with one text section at 0x100, 0x20 bytes: read_dol stops at 0x120
hdr = bytearray(0x100)
struct.pack_into(">I", hdr, 0, 0x100)
struct.pack_into(">I", hdr, 0x90, 0x20)
good = disc("g.iso", b"GBXE51", L.DUMP_SIZE, bytes(hdr) + b"\x01" * 0x20)
assert len(L.read_dol(good)) == 0x120, "DOL size"
assert L.main(["run", "--root", root, "--disc", good]) == 4, "not prepared"
assert L.main(["status", "--root", root, "--disc", good]) == 4, "status not prepared"
assert L.checked_extra(["--volume", "3", "--scale", "1", "--cpu-tl"]) == ["--volume", "3", "--scale", "1", "--cpu-tl"], "settings pass"
for bad in (["--wav", "x"], ["--volume"], ["--card", "x"], ["--image", "x"]):
    try:
        L.checked_extra(bad)
        raise AssertionError("accepted %s" % bad)
    except L.Fail:
        pass
bad_dol = disc("b.iso", b"GBXE51", L.DUMP_SIZE)
with open(bad_dol, "r+b") as f:
    f.seek(0x420)
    f.write(struct.pack(">I", L.DUMP_SIZE - 8))   # main.dol past the end
assert L.main(["status", "--root", root, "--disc", bad_dol]) == 3, "DOL past the end"
os.makedirs(root, exist_ok=True)
inside = os.path.join(root, "game.iso")
shutil.copy(good, inside)
assert L.main(["prepare", "--root", root, "--disc", inside]) == 3, "disc inside DATA"
os.link(good, os.path.join(d, "link.iso"))
assert L.main(["prepare", "--root", root, "--disc", good]) == 3, "hard-linked disc"
os.remove(os.path.join(d, "link.iso"))
zero = disc("z.iso", b"GBXE51", L.DUMP_SIZE)        # DOL offset 0
assert L.main(["status", "--root", root, "--disc", zero]) == 3, "DOL offset 0"
assert L.main(["bogus"]) == 1 and L.main(["run"]) == 1, "bad arguments"
here = os.path.dirname(os.path.abspath(__file__))   # the project's launcher/, or a release's (manifest at its root)
man = [p for p in (os.path.join(here, "recomplauncher.json"), os.path.join(here, "..", "recomplauncher.json")) if os.path.isfile(p)]
assert man, "no recomplauncher.json"
m = json.load(open(man[0]))
assert m["start"]["args"][-1] == "--", "settings must follow --"
for s in m["settings"]:   # every setting's arguments must pass the launcher's whitelist
    for ch in s.get("choices", [{"args": [a.replace("{value}", "1") for a in s.get("args", [])]}]):
        L.checked_extra(ch["args"])
assert any("--accept-downloads" in o["args"] and o.get("required") for o in m["prepare"]["options"]), "downloads option"
pc = os.path.join(here, "pc", "main.cpp")             # the Windows launcher asks again for a new NDK pin
if os.path.isfile(pc):
    assert L.NDK_SHA256 in open(pc, encoding="utf-8").read(), "main.cpp's NDK_SHA256 differs from the launcher's"
    assert L.ADB_SHA256 in open(pc, encoding="utf-8").read(), "main.cpp's ADB_SHA256 differs from the launcher's"
assert L.PHONE_PACK in open(os.path.join(L.PROJECT, "android", "app", "src", "dm2gc", "app", "GameActivity.java"), encoding="utf-8").read()
zp = os.path.join(d, "t.zip")                       # unzip: keeps the prefix's members, drops skipped folders
import zipfile  # noqa: E402
with zipfile.ZipFile(zp, "w") as z:
    z.writestr("top/bin/a.txt", "a")
    z.writestr("top/skip/b.txt", "b")
    z.writestr("other/c.txt", "c")
L.unzip(zp, os.path.join(d, "u"), "top/", ("skip",))
assert sorted(os.listdir(os.path.join(d, "u"))) == ["bin"], "unzip prefix and skip"
with zipfile.ZipFile(zp, "w") as z:
    z.writestr("top/../../evil.txt", "x")
try:
    L.unzip(zp, os.path.join(d, "u2"), "top/")
    raise AssertionError("unzip wrote outside its folder")
except L.Fail:
    pass
assert not os.path.exists(os.path.join(d, "evil.txt")), "zip slip"
shutil.rmtree(d)
print("launcher self-check: ok")

