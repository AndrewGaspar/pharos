from oi import *
import sys, bisect
# function starts from .pdata (RUNTIME_FUNCTION: begin, end, unwind)
pd = [(nm, va, vs) for nm, va, vs, ch in secs if nm == '.pdata'][0]
arr = np.frombuffer(B[pd[1]:pd[1] + pd[2] // 12 * 12], dtype='<u4').reshape(-1, 3)
arr = arr[arr[:, 0] != 0]
order = np.argsort(arr[:, 0])
begins = arr[order, 0]
ends = arr[order, 1]


def func_of(rva):
    i = int(np.searchsorted(begins, rva, side='right')) - 1
    if i >= 0 and begins[i] <= rva < ends[i]: return int(begins[i])
    return None


for a in sys.argv[1:]:
    t = int(a, 16)
    hits = rel_refs(t)
    print('refs to %x: %d' % (t, len(hits)))
    for h in hits[:60]:
        # find instruction start: try a few back offsets
        line = ''
        for back in range(1, 12):
            s = h - back
            ins = list(md.disasm(B[s:s + 16], s, 1))
            if ins and ins[0].address + ins[0].size >= h + 4 and ins[0].address + ins[0].size <= h + 9:
                line = '%s %s' % (ins[0].mnemonic, ins[0].op_str)
                break
        fn = func_of(h)
        print('  %x  in %s  %s' % (h, ('%x' % fn) if fn else '?', line))
