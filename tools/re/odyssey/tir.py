# tir.py NAME... : TypeInfo record, parent chain, constructor disassembly and the vtables it stores.
from ti import *
import sys, re


def recname(p):
    return cstr(q(p) - base) if is_img(q(p)) else None


def is_img(v): return base <= v < base + len(B)


def ctor_vtables(c, n=0x400):
    out = []
    for _ in range(3):
        ins = next(md.disasm(B[c:c + 16], c, 1))
        if ins.mnemonic == 'jmp' and ins.op_str.startswith('0x'): c = int(ins.op_str, 16)
        else: break
    last = None
    this = {'rcx'}
    for ins in md.disasm(B[c:c + n], c):
        mm = re.search(r'\[rip ([+-]) 0x([0-9a-f]+)\]', ins.op_str)
        mt = re.match(r'(r[a-z0-9]+), rcx$', ins.op_str)
        if ins.mnemonic == 'mov' and mt: this.add(mt[1])
        if ins.mnemonic == 'call': this.discard('rcx')
        if ins.mnemonic == 'lea' and mm and ins.op_str.startswith('rax'):
            last = ins.address + ins.size + (1 if mm[1] == '+' else -1) * int(mm[2], 16)
        elif ins.mnemonic == 'mov' and last:
            ms = re.match(r'qword ptr \[(r[a-z0-9]+)\], rax$', ins.op_str)
            if ms and ms[1] in this:
                out.append(last); last = None
        if ins.mnemonic in ('ret',): break
    return out


if __name__ == '__main__':
    for nm in sys.argv[1:]:
        for r, p in records(nm):
            chain = []
            pp = q(p + 0x28)
            while is_img(pp) and len(chain) < 8:
                chain.append(recname(pp - base) or '?')
                pp = q(pp - base + 0x28)
            c = q(p + 0x40) - base if is_img(q(p + 0x40)) else None
            vts = ctor_vtables(c) if c else []
            print('%s rec %x size %x ctor %s parents %s vtables %s' % (nm, p, d(p + 0x10), ('%x' % c) if c else '-', ' > '.join(chain), ' '.join('%x' % v for v in vts)))
