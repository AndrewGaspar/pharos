# Odyssey image helpers (dump: file offset = RVA). IMG=<dump of the running ACOdyssey.exe image, read from
# /proc/<pid>/mem with unreadable pages zeroed>. Engine code is the first section (RVA 0x1000-0x4036000), data
# .idata/.sbss; the protector's sections are not analysed. Needs numpy and capstone.
import mmap, struct, re, os
import numpy as np
import capstone
IMG = os.environ.get('IMG', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'img'))
_fh = open(IMG, 'rb')
m = mmap.mmap(_fh.fileno(), 0, access=mmap.ACCESS_READ)
pe = struct.unpack_from('<I', m, 0x3c)[0]
base = struct.unpack_from('<Q', m, pe + 48)[0]
nsec = struct.unpack_from('<H', m, pe + 6)[0]
optsz = struct.unpack_from('<H', m, pe + 20)[0]
secs = []
for i in range(nsec):
    o = pe + 24 + optsz + i * 40
    nm = m[o:o + 8].rstrip(b'\0').decode(errors='replace')
    vs, va = struct.unpack_from('<II', m, o + 8)
    ch = struct.unpack_from('<I', m, o + 36)[0]
    secs.append((nm, va, vs, ch))
B = bytes(m)
q64 = np.frombuffer(B[:len(B) // 8 * 8], dtype='<u8')
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
md.detail = False


def q(r): return struct.unpack_from('<Q', B, r)[0]
def d(r): return struct.unpack_from('<I', B, r)[0]
def f(r): return struct.unpack_from('<f', B, r)[0]


def cstr(r):
    if not 0 <= r < len(B): return None
    e = B.find(b'\0', r, r + 200)
    t = B[r:e]
    return t.decode() if t and all(32 <= c < 127 for c in t) else None


def ptrs_to(rva):
    """8-aligned qwords equal to base+rva -> list of rvas."""
    return [int(i) * 8 for i in np.nonzero(q64 == base + rva)[0]]


def is_code(rva):
    for nm, va, vs, ch in secs:
        if va <= rva < va + vs: return bool(ch & 0x20000000)
    return False


def dis(rva, n=0x100, stop=True):
    out = []
    for ins in md.disasm(B[rva:rva + n], rva):
        t = '%x: %s %s' % (ins.address, ins.mnemonic, ins.op_str)
        if '[rip' in ins.op_str:
            mm = re.search(r'\[rip ([+-]) 0x([0-9a-f]+)\]', ins.op_str)
            if mm:
                tgt = ins.address + ins.size + (1 if mm[1] == '+' else -1) * int(mm[2], 16)
                s = cstr(tgt)
                t += '   ; r%x%s' % (tgt, (' "%s"' % s) if s and len(s) > 3 else '')
        out.append(t)
        if stop and ins.mnemonic in ('ret', 'int3'): break
    return '\n'.join(out)


_textsecs = [(va, vs) for nm, va, vs, ch in secs if ch & 0x20000000]


def rel_refs(target, kinds=('call', 'jmp', 'lea', 'mov')):
    """rip-relative refs to target (call/jmp rel32 and [rip+x]) by brute force over code."""
    res = []
    for va, vs in _textsecs:
        seg = np.frombuffer(B[va:va + vs], dtype=np.uint8)
        # rel32 at position p (disp ends at p+4): target = va + p + 4 + rel
        n = len(seg) - 4
        rel = (seg[:n].astype(np.int64) | (seg[1:n + 1].astype(np.int64) << 8) | (seg[2:n + 2].astype(np.int64) << 16) | (seg[3:n + 3].astype(np.int64) << 24))
        rel = np.where(rel >= 1 << 31, rel - (1 << 32), rel)
        pos = np.arange(n, dtype=np.int64) + va + 4
        hits = np.nonzero(pos + rel == target)[0]
        for h in hits:
            res.append(int(h) + va)  # rva of the disp
    return res
