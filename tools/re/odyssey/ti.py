from oi import *
import sys, os
_names = None


def names():
    global _names
    if _names is None:
        _names = {}
        for line in open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'strings.txt')):
            p = line.split(None, 1)
            if len(p) == 2: _names.setdefault(p[1].rstrip('\n'), int(p[0], 16))
    return _names


def rv(v): return (v - base) if base <= v < base + len(B) else None


def fmt(v):
    r = rv(v)
    return ('r%x' % r) if r is not None else ('%x' % v)


def records(nm):
    r = names().get(nm)
    if r is None: return []
    return [(r, p) for p in ptrs_to(r)]


if __name__ == '__main__':
    for nm in sys.argv[1:]:
        recs = records(nm)
        if not recs: print(nm, 'none')
        for r, p in recs:
            print('%s: str %x rec %x size %x | %s' % (nm, r, p, d(p + 0x10), ' '.join(fmt(q(p + i * 8)) for i in range(12))))
def is_img(v): return base <= v < base + len(B)
