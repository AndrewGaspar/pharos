# vtcmp.py VT [VT2 ...]: vtable slots side by side (slots that differ from the first column's are marked)
from oi import *
import sys
vts = [int(a, 16) for a in sys.argv[1:]]
n = 0
while n < 120:
    v = q(vts[0] + n * 8)
    if not (base + 0x1000 <= v < base + 0x4036000): break
    n += 1
for i in range(n):
    row = []
    for t in vts:
        v = q(t + i * 8)
        row.append('%8x' % (v - base) if base <= v < base + len(B) else '       -')
    mark = '*' if len(set(row)) > 1 else ' '
    print('%3d +%03x %s %s' % (i, i * 8, mark, ' '.join(row)))
