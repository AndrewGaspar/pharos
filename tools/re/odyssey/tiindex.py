# tiindex.py: every TypeInfo record in the dump (name ptr at +0, size at +0x10, ctor at +0x40)
# -> ti.json {rec_rva: [name, size, ctor, vtable]} and vt.json {vtable_rva: name}
from tir import *
import json

import oi, tir
def is_code(r): return 0x1000 <= r < 0x4036000
oi.is_code = is_code; tir.is_code = is_code
recs = {}
data = [(va, vs) for nm, va, vs, ch in secs if nm in ('.idata', '.sbss')]
for va, vs in data:
    arr = q64[va // 8:(va + vs) // 8]
    lo, hi = base, base + len(B)
    idx = np.nonzero((arr >= lo) & (arr < hi))[0]
    for i in idx:
        p = va + int(i) * 8
        if p + 0x48 > len(B): continue
        nmv = q(p) - base
        ct = q(p + 0x40)
        if not (base <= ct < base + len(B)) or not is_code(ct - base): continue
        sz = q(p + 0x10)
        if sz == 0 or sz > 0x1000000: continue
        nm = cstr(nmv)
        if not nm or not re.match(r'^[A-Za-z_][A-Za-z0-9_:<>, ]*$', nm): continue
        recs[p] = [nm, sz, ct - base]
print(len(recs), 'records')
vt = {}
for p, (nm, sz, c) in recs.items():
    try:
        v = ctor_vtables(c)
    except Exception:
        v = []
    recs[p].append(v[-1] if v else None)
    if v: vt.setdefault(v[-1], nm)
json.dump({'%x' % k: v for k, v in recs.items()}, open('ti.json', 'w'))
json.dump({'%x' % k: v for k, v in vt.items()}, open('vt.json', 'w'))
print(len(vt), 'vtables')
