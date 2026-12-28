"""Summarise "prof" samples of a phone log by function. usage: python -I prof.py LOG LIBDIR NM"""
import bisect, collections, subprocess, sys

log, libdir, nm = sys.argv[1:4]
syms, count, cores, libs = {}, collections.Counter(), {}, collections.Counter()


def table(lib):
    if lib not in syms:
        try:
            out = subprocess.run([nm, "--defined-only", "-n", f"{libdir}/{lib}"], capture_output=True, text=True).stdout
        except OSError:
            out = ""
        t = [(int(a, 16), n) for a, k, n in (ln.split()[:3] for ln in out.splitlines() if len(ln.split()) >= 3) if k in "tTwW"]
        syms[lib] = ([a for a, _ in t], [n for _, n in t])
    return syms[lib]


for ln in open(log, errors="replace"):
    p = ln.split()
    if len(p) != 4 or p[0] != "prof":
        continue
    if p[1] == "core":
        cores[p[2]] = int(p[3]); continue
    addrs, names = table(p[1])
    i = bisect.bisect_right(addrs, int(p[2], 16)) - 1
    count[(p[1], names[i] if i >= 0 else "?")] += int(p[3]); libs[p[1]] += int(p[3])
tot = sum(count.values()) or 1
print("samples", tot, "cores", cores)
print("  ".join(f"{k} {100 * v / tot:.1f}%" for k, v in libs.most_common(8)))
for (lib, name), v in count.most_common(32):
    print(f"{100 * v / tot:5.1f}%  {lib:22s} {name}")
