#!/bin/bash
# gw.sh ADDR[,ADDR...] [len=4] [kind=watch|rwatch|awatch] [hits=20] [secs=20]: hardware watchpoints (up to 4) on a
# lab instance's ACOdyssey.exe via gdb from the lab machine's host (INST=<instance>, default touch-dt). Prints the
# accessing instructions as image RVAs (tools/npc-re/hwwatch.py; BSTACK=n also prints return-address guesses).
# rwatch traps after the instruction, on reads and writes. gdb always deletes the debug registers and detaches.
here=$(cd "$(dirname "$0")" && pwd)
pid=$(python3 "$here/mem.py" pid) || exit 1
base=$(python3 "$here/mem.py" base)
secs=${5:-20}
WADDR=$1 WLEN=${2:-4} WKIND=${3:-watch} WN=${4:-20} WSECS=$secs WBASE=${base#0x} BSTACK=${BSTACK:-0} WPER=${WPER:-1} \
  timeout -s INT -k 20 $((secs + 30)) gdb -p "$pid" -batch -x "$here/../../npc-re/hwwatch.py" 2>&1 |
  grep -vE "^\[New Thread|New LWP|^Old value|^New value|^Value = |hit Hardware|hit Read|hit Acc|^\[Thread|^warning|^$|Reading symbols|Missing separate|^0x0000|Download|debuginfod"
