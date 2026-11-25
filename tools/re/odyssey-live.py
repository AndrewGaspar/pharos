#!/usr/bin/env python3
# odyssey-live.py CMD ... : host-side reads of a lab instance's ACOdyssey.exe 1.5.6 (run on the lab
# machine: INST=<instance>, default touch-dt). Reads /proc/<pid>/mem of the game in that instance's
# container; `pick` and `wb` write (lab tests only). Names vtables from /tmp/aegis-dlg-vt.json if present
# (vtable RVA -> TypeInfo name, built from the image's TypeInfo records; docs/DIALOGUE.md, Method).
#   vt RVA [BYTES] [MAX]      heap objects whose first qword is base+RVA, dumped as qwords
#   rq ADDR N                 N qwords at ADDR (hex)
#   obj ADDR BYTES            annotated dump: qwords, pointer targets' vtables, strings
#   str ADDR                  C string / UTF-16 string at ADDR
#   find TEXT [utf16]         every occurrence of TEXT (ascii/utf8, or utf16le) in rw memory
#   findq VALUE               every 8-aligned qword == VALUE (hex) in rw memory
#   base                      image base
#   owner ADDR... N           nearest preceding vtable pointer (within N bytes) of each address
#   strref TEXT [utf8]        each copy of TEXT, its whole string and the objects pointing at it
#   imgq VALUE...             RVAs in the image's writable data holding VALUE (static roots)
#   watch SECS                poll the subtitle line and the active choice set; print changes
#   snap FILE [ADDR...] / diff A B   DialogueInstance snapshots and their changed dwords
#   pick N                    write the choice module's highlight/picked index (data-level pick)
#   wb ADDR BYTE              write one byte
import os, re, struct, sys, glob

INST = os.environ.get('INST', 'touch-dt')


def find_pid():
    cid = None
    import subprocess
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
img_end = max(b for a, b, pr, path in maps if path.endswith('ACOdyssey.exe'))


def read(a, n):
    try:
        mem.seek(a)
        return mem.read(n)
    except (OSError, ValueError, OverflowError):
        return None


def q(a):
    b = read(a, 8)
    return struct.unpack('<Q', b)[0] if b and len(b) == 8 else None


def isimg(v): return v is not None and base <= v < img_end


def rw_regions():
    for a, b, pr, path in maps:
        if pr.startswith('rw') and (path == '' or path.startswith('[heap]')) and b - a <= 1 << 32:
            yield a, b


def cstr(a, n=200):
    b = read(a, n)
    if not b: return None
    e = b.find(b'\0')
    t = b[:e if e >= 0 else n]
    try:
        s = t.decode('utf-8')
    except UnicodeDecodeError:
        return None
    return s if len(s) >= 2 and all(c.isprintable() for c in s) else None


def wstr(a, n=400):
    b = read(a, n)
    if not b: return None
    e = 0
    while e + 1 < len(b) and (b[e] or b[e + 1]): e += 2
    try:
        s = b[:e].decode('utf-16le')
    except UnicodeDecodeError:
        return None
    return s if len(s) >= 2 and all(c.isprintable() for c in s) else None


try:
    import json
    VT = json.load(open('/tmp/aegis-dlg-vt.json'))
except Exception:
    VT = {}


def vtn(r): return VT.get('%x' % r, '')


def ann(v):
    if v is None: return '?'
    if isimg(v): return 'r%x%s' % (v - base, (' ' + vtn(v - base)) if vtn(v - base) else '')
    s = ''
    if 0x10000 < v < 0x7fffffffffff:
        t = q(v)
        if isimg(t): s = '->[r%x %s]' % (t - base, vtn(t - base))
        else:
            c = cstr(v, 120)
            if c: s = '->"%s"' % c[:80]
            else:
                w = wstr(v, 200)
                if w: s = '->u"%s"' % w[:80]
    return '%x%s' % (v, s)


def obj(a, n):
    out = []
    for o in range(0, n, 8):
        v = q(a + o)
        if v is None: break
        lo, hi = v & 0xffffffff, v >> 32
        f = struct.unpack('<ff', struct.pack('<Q', v))
        extra = ''
        if v and not (0x10000 < v < 0x7fffffffffff) and not isimg(v):
            extra = ' (%d,%d | %.4g,%.4g)' % (lo, hi, f[0], f[1])
        out.append('  +%03x %s%s' % (o, ann(v), extra))
    return '\n'.join(out)


def scan_q(val, maxn=200):
    import numpy as np
    hits = []
    for a, b in rw_regions():
        step = 1 << 24
        for s in range(a, b, step):
            buf = read(s, min(step, b - s))
            if not buf: continue
            arr = np.frombuffer(buf[:len(buf) // 8 * 8], dtype='<u8')
            for i in np.nonzero(arr == val)[0]:
                hits.append(s + int(i) * 8)
                if len(hits) >= maxn: return hits
    return hits


def scan_bytes(needle, maxn=50):
    hits = []
    for a, b in rw_regions():
        step = 1 << 24
        for s in range(a, b, step):
            buf = read(s, min(step + len(needle), b - s))
            if not buf: continue
            i = buf.find(needle)
            while i >= 0 and i < step:
                hits.append(s + i)
                if len(hits) >= maxn: return hits
                i = buf.find(needle, i + 1)
    return hits


cmd = sys.argv[1]
a = sys.argv[2:]
if cmd == 'base':
    print('pid %d base %x' % (pid, base))
elif cmd == 'vt':
    n = int(a[1], 16) if len(a) > 1 else 0x80
    mx = int(a[2]) if len(a) > 2 else 8
    hits = scan_q(base + int(a[0], 16), 1000)
    print('vtable r%s: %d instances' % (a[0], len(hits)))
    for h in hits[:mx]:
        print('obj %x' % h)
        print(obj(h, n))
elif cmd == 'rq':
    print(obj(int(a[0], 16), int(a[1], 16) * 8 if len(a) > 1 else 0x80))
elif cmd == 'obj':
    print(obj(int(a[0], 16), int(a[1], 16) if len(a) > 1 else 0x80))
elif cmd == 'str':
    x = int(a[0], 16)
    print(repr(cstr(x, 2000)), repr(wstr(x, 4000)))
elif cmd == 'find':
    t = a[0].encode('utf-16le') if len(a) > 1 and a[1] == 'utf16' else a[0].encode()
    for h in scan_bytes(t):
        print('%x' % h)
elif cmd == 'findq':
    for h in scan_q(int(a[0], 16)):
        print('%x' % h)
elif cmd == 'owner':
    # nearest preceding qword (within N bytes) that points to an image address whose qword is in the image (a vtable)
    n = int(a[-1], 16)
    for x in a[:-1]:
        x = int(x, 16)
        for o in range(0, n, 8):
            v = q(x - o)
            if isimg(v) and isimg(q(v)):
                print('%x: owner %x vt r%x (+%x)' % (x, x - o, v - base, o)); break
        else:
            print('%x: none' % x)
elif cmd == 'strref':
    # strref TEXT [utf8]: every utf16 (or utf8) copy of TEXT, its start, the whole string, and the
    # objects that point at the start (nearest preceding vtable within 0x400)
    u8 = len(a) > 1 and a[1] == 'utf8'
    t = a[0].encode() if u8 else a[0].encode('utf-16le')
    seen = set()
    for h in scan_bytes(t, 20):
        s = h
        if u8:
            while s > h - 4000 and read(s - 1, 1) not in (b'\0', None): s -= 1
        else:
            while s > h - 8000 and read(s - 2, 2) not in (b'\0\0', None): s -= 2
        if s in seen: continue
        seen.add(s)
        txt = cstr(s, 4000) if u8 else wstr(s, 8000)
        print('string %x: %r' % (s, (txt or '')[:160]))
        for r in scan_q(s, 10):
            line = '   ref at %x' % r
            for o in range(0, 0x400, 8):
                v = q(r - o)
                if isimg(v) and isimg(q(v)):
                    line += '  owner %x %s +%x' % (r - o, vtn(v - base) or ('r%x' % (v - base)), o); break
            print(line)
elif cmd == 'watch':
    # watch SECS: poll the subtitle manager and the active choice module; print changes
    import time
    secs = float(a[0])
    mgr = q(base + 0x59eed30)
    last = None
    t0 = time.time()
    while time.time() - t0 < secs:
        m = q(base + 0x59eed30)
        txt = wstr(q(m + 0x118) or 0, 600) if q(m + 0x118) else None
        spk = wstr(q(m + 0x120) or 0, 100) if q(m + 0x120) else None
        raw = read(m + 0x8, 0x130)
        mod = q(base + 0x5b06180)
        ch = None
        if mod:
            n = (struct.unpack('<I', read(mod + 0x238, 4))[0]) >> 17
            arr = q(mod + 0x230)
            items = []
            for i in range(min(n, 8)):
                vm = q(arr + i * 8)
                items.append('%s[%x]' % (wstr(q(vm + 0x20), 200), struct.unpack('<I', read(vm + 0x40, 4))[0]))
            hl = struct.unpack('<i', read(mod + 0x228, 4))[0]
            pk = struct.unpack('<i', read(mod + 0x268, 4))[0]
            ch = 'choices hl=%d picked=%d %s' % (hl, pk, ' | '.join(items))
        cur = (spk, txt, ch)
        if cur != last:
            print('%6.2f  %s: %s   %s' % (time.time() - t0, spk, txt, ch or 'no choice module'))
            sys.stdout.flush()
            last = cur
        time.sleep(0.05)
elif cmd == 'pick':
    # pick N: write the active choice module's highlighted (+0x228) and picked (+0x268) index (lab test only)
    n = int(a[0])
    mod = q(base + 0x5b06180)
    if not mod or q(mod) != base + 0x441e8f0: sys.exit('no active DialoguePlayerChoiceModule')
    cnt = struct.unpack('<I', read(mod + 0x238, 4))[0] >> 17
    if not 0 <= n < cnt: sys.exit('index out of range (%d choices)' % cnt)
    w = open('/proc/%d/mem' % pid, 'r+b', buffering=0)
    w.seek(mod + 0x228); w.write(struct.pack('<i', n))
    w.seek(mod + 0x268); w.write(struct.pack('<i', n))
    print('picked %d of %d' % (n, cnt))
elif cmd == 'snap':
    # snap FILE: save every DialogueInstance (0x2100 bytes) and the subtitle manager to FILE (pickle)
    import pickle
    objs = {}
    for h in ([int(x, 16) for x in a[1:]] or scan_q(base + 0x43b7fc0, 100)):
        objs[h] = read(h, 0x2100)
    m = q(base + 0x59eed30)
    objs['mgr'] = read(m, 0x130)
    pickle.dump(objs, open(a[0], 'wb'))
    print(len(objs), 'objects')
elif cmd == 'diff':
    # diff A B: dwords that changed between two snaps (non-pointer-looking values)
    import pickle
    A = pickle.load(open(a[0], 'rb')); Bs = pickle.load(open(a[1], 'rb'))
    for k in A:
        if k not in Bs or not A[k] or not Bs[k]: continue
        x, y = A[k], Bs[k]
        ch = []
        for o in range(0, min(len(x), len(y)), 4):
            u, v = x[o:o + 4], y[o:o + 4]
            if u != v:
                ch.append('+%x:%s->%s' % (o, u[::-1].hex(), v[::-1].hex()))
        if ch:
            print(k if k == 'mgr' else '%x' % k, len(ch), ' '.join(ch[:60]))
elif cmd == 'wb':
    w = open('/proc/%d/mem' % pid, 'r+b', buffering=0)
    w.seek(int(a[0], 16)); w.write(bytes([int(a[1], 16)]))
    print('ok')
elif cmd == 'imgq':
    # imgq VALUE...: RVAs in the image's writable data holding VALUE (static roots)
    import numpy as np
    vals = [int(x, 16) for x in a]
    for lo, hi, pr, path in maps:
        if not (base <= lo < base + 0x6000000) or not pr.startswith('rw'): continue
        buf = read(lo, hi - lo)
        if not buf: continue
        arr = np.frombuffer(buf[:len(buf) // 8 * 8], dtype='<u8')
        for v in vals:
            for i in np.nonzero(arr == v)[0]:
                print('%x at r%x' % (v, lo + int(i) * 8 - base))
