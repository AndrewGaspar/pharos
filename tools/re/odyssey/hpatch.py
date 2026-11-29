# gdb -p PID -batch -x hpatch.py (env: HADDR=<abs hex>, HREG=rdi, HOFF=0x28, HVAL=<float>, HSECS=<secs>)
# A hardware execution breakpoint (no code bytes changed): at each hit writes a float at REG+OFF, then
# continues; deletes the breakpoint and detaches after HSECS. Used to try a data change at an exact point of
# a frame before writing a patch (docs/ENGINE_NOTES.md, "Odyssey: sun shadow distance ...", the proof).
# Wrapper: gw.sh (same folder) for watchpoints; e.g.
#   HADDR=$(printf %x $((BASE + 0x1956ae3))) HREG=rdi HOFF=0x28 HVAL=1.7777778 HSECS=10 \
#     timeout -s INT 40 gdb -p $(python3 mem.py pid) -batch -x hpatch.py
import gdb, os, time
addr = int(os.environ["HADDR"], 16); reg = os.environ.get("HREG", "rdi"); off = int(os.environ.get("HOFF", "0x28"), 16)
val = float(os.environ.get("HVAL", "1.7777778")); secs = float(os.environ.get("HSECS", "10"))
gdb.execute("set pagination off"); gdb.execute("set confirm off")
for sig in ["SIGSEGV","SIGUSR1","SIGUSR2","SIGILL","SIGBUS","SIGFPE","SIGALRM","SIGCHLD","SIGPIPE","SIGIO","SIGPROF","SIGWINCH","SIGQUIT","SIGABRT","SIGSYS","SIG32","SIG33","SIG34"]:
    try: gdb.execute("handle %s nostop noprint pass" % sig, to_string=True)
    except gdb.error: pass
gdb.execute("hbreak *0x%x" % addr, to_string=True)
end = time.time() + secs; n = 0; old = None
while time.time() < end:
    try: gdb.execute("continue", to_string=True)
    except (gdb.error, KeyboardInterrupt) as e: print("stopped", e); break
    p = int(gdb.parse_and_eval("$%s" % reg)) + off
    if old is None: old = float(gdb.parse_and_eval("*(float*)%d" % p))
    gdb.execute("set var *(float*)%d = %r" % (p, val)); n += 1
print("hits", n, "old", old, "wrote", val)
gdb.execute("delete", to_string=True); gdb.execute("detach")
