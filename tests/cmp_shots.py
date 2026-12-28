"""Compare same-named PPM shots of two folders: python -I tests/cmp_shots.py REF NEW"""
import os, sys
for n in sorted(set(os.listdir(sys.argv[1])) & set(os.listdir(sys.argv[2]))):
    a, b = (open(os.path.join(d, n), "rb").read() for d in sys.argv[1:3])
    if len(a) != len(b): print(n, "size differs"); continue
    d = [abs(x - y) for x, y in zip(a[17::7], b[17::7])]
    print(n, "max", max(d), "over 2:", sum(v > 2 for v in d), "of", len(d), "mean %.3f" % (sum(d) / len(d)))
