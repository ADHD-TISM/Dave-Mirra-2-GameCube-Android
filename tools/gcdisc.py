"""Extract a GameCube disc image: main.dol, apploader, bi2/boot headers and the FST file tree.

usage: python -I gcdisc.py IMAGE.iso OUTDIR
"""
import os
import struct
import sys


def main(image, out):
    with open(image, "rb") as f:
        def rd(off, n):
            f.seek(off)
            b = f.read(n)
            if len(b) != n:
                raise SystemExit(f"short read at {off:#x}")
            return b

        boot = rd(0, 0x440)
        gid = boot[:6].decode("ascii")
        dol_off, fst_off, fst_size = struct.unpack(">III", rd(0x420, 12))
        os.makedirs(os.path.join(out, "sys"), exist_ok=True)
        open(os.path.join(out, "sys", "boot.bin"), "wb").write(boot)
        open(os.path.join(out, "sys", "bi2.bin"), "wb").write(rd(0x440, 0x2000))
        al_size, al_trailer = struct.unpack(">II", rd(0x2440 + 0x14, 8))
        open(os.path.join(out, "sys", "apploader.img"), "wb").write(rd(0x2440, 0x20 + al_size + al_trailer))

        # DOL size = max(section offset + size) over 7 text + 11 data sections
        hdr = rd(dol_off, 0x100)
        offs = struct.unpack(">18I", hdr[0:72])
        sizes = struct.unpack(">18I", hdr[0x90:0x90 + 72])
        dol_size = max([0x100] + [o + s for o, s in zip(offs, sizes) if s])
        open(os.path.join(out, "sys", "main.dol"), "wb").write(rd(dol_off, dol_size))

        fst = rd(fst_off, fst_size)
        open(os.path.join(out, "sys", "fst.bin"), "wb").write(fst)
        count = struct.unpack(">I", fst[8:12])[0]
        strtab = count * 12

        def name(i):
            noff = struct.unpack(">I", fst[i * 12:i * 12 + 4])[0] & 0xFFFFFF
            end = fst.index(b"\0", strtab + noff)
            return fst[strtab + noff:end].decode("shift_jis")

        nfiles = 0
        root = os.path.join(out, "files")

        def walk(first, last, path):
            nonlocal nfiles
            i = first
            while i < last:
                word, a, b = struct.unpack(">III", fst[i * 12:i * 12 + 12])
                n = name(i)
                if n in ("", ".", "..") or "/" in n or "\\" in n:
                    raise SystemExit(f"bad FST name {n!r}")  # trust boundary: never write outside OUTDIR
                p = os.path.join(path, n)
                if word >> 24:  # directory: b = index of next entry after this dir
                    os.makedirs(p, exist_ok=True)
                    walk(i + 1, b, p)
                    i = b
                else:
                    with open(p, "wb") as o:
                        left, pos = b, a
                        while left:
                            chunk = rd(pos, min(left, 1 << 22))
                            o.write(chunk)
                            pos += len(chunk)
                            left -= len(chunk)
                    nfiles += 1
                    i += 1

        os.makedirs(root, exist_ok=True)
        walk(1, count, root)
        print(f"{gid}: dol at {dol_off:#x} ({dol_size} bytes), {nfiles} files")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(sys.argv[1], sys.argv[2])
