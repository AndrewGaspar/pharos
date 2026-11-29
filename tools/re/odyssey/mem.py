#!/usr/bin/env python3
# mem.py CMD ... : host-side reads of a lab instance's ACOdyssey.exe (run on the lab machine; INST=<instance>,
# default touch-dt). Reads /proc/<pid>/mem of the game in that instance's container (docs/ENGINE_NOTES.md,
# "Odyssey: sun shadow distance follows the frame's aspect").
#   base | pid
#   findf F1 [F2 ...]        every run of these float32 values (their exact float32 bits) in rw memory
#   findb HEX                every occurrence of the bytes in rw memory
#   rf ADDR N                N float32 at ADDR (hex)
#   rq ADDR N                N qwords (pointers into the image marked img+RVA)
#   fp VALUE RANGE           8-aligned qwords in [VALUE-RANGE, VALUE] (who points into a struct)
import os, re, struct, sys, glob, subprocess
INST = os.environ.get('INST', 'touch-dt')


def find_pid():
    cid = None
    for l in subprocess.run(['podman', 'ps', '--no-trunc', '--format', '{{.ID}} {{.Names}}'], capture_output=True, text=True).stdout.splitlines():
        i, n = l.split()
        if n == 'quiver-lab-' + INST: cid = i
    if not cid: sys.exit('no container for ' + INST)
    for d in glob.glob('/proc/[0-9]*'):
        try:
            if 'ACOdyssey' not in open(d + '/comm').read(): continue
            if cid in open(d + '/cgroup').read(): return int(d[6:])
        except OSError:
            pass
    sys.exit('game not running in ' + INST)


pid = find_pid()
mem = open('/proc/%d/mem' % pid, 'rb', buffering=0)
maps = []
base = None
for l in open('/proc/%d/maps' % pid):
    p = l.split()
    a, b = (int(x, 16) for x in p[0].split('-'))
    path = p[5] if len(p) > 5 else ''
    maps.append((a, b, p[1], path))
    if path.endswith('ACOdyssey.exe') and (base is None or a < base): base = a


def read(a, n):
    mem.seek(a)
    return mem.read(n)


def rw_regions():
    for a, b, perm, path in maps:
        if perm[0] == 'r' and perm[1] == 'w' and b - a < (1 << 32) and not path.startswith('/dev'):
            yield a, b, path


def scan(pat):
    out = []
    for a, b, path in rw_regions():
        step = 1 << 24
        for s in range(a, b, step):
            try:
                d = read(s, min(step + len(pat), b - s))
            except OSError:
                continue
            i = d.find(pat)
            while i >= 0:
                if i < step: out.append(s + i)
                i = d.find(pat, i + 1)
    return out


def tag(a):
    if base and base <= a < base + 0x12000000: return 'img+%x' % (a - base)
    return '%x' % a


cmd = sys.argv[1]
if cmd == 'base': print(hex(base))
elif cmd == 'pid': print(pid)
elif cmd == 'findf':
    pat = b''.join(struct.pack('<f', float(x)) for x in sys.argv[2:])
    for a in scan(pat)[:200]: print(tag(a))
elif cmd == 'findb':
    for a in scan(bytes.fromhex(sys.argv[2]))[:200]: print(tag(a))
elif cmd == 'rf':
    a = int(sys.argv[2], 16); n = int(sys.argv[3])
    v = struct.unpack('<%df' % n, read(a, 4 * n))
    for i in range(0, n, 4): print('%x: %s' % (a + 4 * i, ' '.join('%12.6g' % x for x in v[i:i + 4])))
elif cmd == 'rq':
    a = int(sys.argv[2], 16); n = int(sys.argv[3])
    v = struct.unpack('<%dQ' % n, read(a, 8 * n))
    for i, x in enumerate(v): print('%x: %016x %s' % (a + 8 * i, x, tag(x) if base and base <= x < base + 0x12000000 else ''))
elif cmd == "fp":
    import array
    v = int(sys.argv[2], 16); rg = int(sys.argv[3], 16)
    lo, hi = v - rg, v
    n = 0
    for a, b, perm, path in maps:
        if perm[0] != "r" or b - a > (1 << 32) or path.startswith("/dev"): continue
        if not (perm[1] == "w" or "ACOdyssey" in path): continue
        step = 1 << 24
        for s in range(a, b, step):
            try: d = read(s, min(step, b - s))
            except OSError: continue
            arr = array.array("Q", d[:len(d) // 8 * 8])
            for i, x in enumerate(arr):
                if lo <= x <= hi:
                    print("%s -> %x (+%x)" % (tag(s + 8 * i), x, v - x)); n += 1
                    if n > 60: sys.exit(0)
