#!/bin/bash
# agy-brd.sh <pizero|pico2|weact> <arm|riscv> [reset|build]
# Agy-ShLib board test: build, flash over SWD, read the counters. It never opens
# a serial port. "reset": only restart the board and read. "build": only build.
# Another probe: PROBE="0xc251 0xf001" agy-brd.sh pico2 arm (numbers from lsusb).
# QUIRK=enable: for a probe that fails on the last block of each transfer.
B=$1; ISA=$2; MODE=$3
HERE=$(cd "$(dirname "$0")" && pwd); R=${REPO:-$(cd "$HERE/../../.." && pwd)}
cd "$R" || exit 1
RV=$R/.claude/skills/board-test/rvread.tcl
case $B in
  pizero) V="0x0416 0x5951"; SIZE=0x1000000; SECT=4096;;
  pico2)  V="0x2e8a 0x000c"; SIZE=0x400000;  SECT=1024;;
  weact)  V="0x2e8a 0x000c"; SIZE=0x1000000; SECT=4096;;
  *) sed -n '2,6p' "$0"; exit 1;;
esac
V=${PROBE:-$V}; export QUIRK=${QUIRK:-disable}
case $ISA in arm) NM=arm-none-eabi-nm;; riscv) NM=riscv-none-elf-nm;; *) sed -n '2,6p' "$0"; exit 1;; esac
if grep -q agy-weact-arm agy-shlib/CMakePresets.json; then PSRAM=0; else PSRAM=1; fi
[ $B = pizero ] && WANT=1 || WANT=0
if [ $PSRAM != $WANT ]; then
  echo "$B belongs to the other project (pizero: cortex-m33-pico2-smp-8.x; pico2, weact: mmu-pico2-smp-8.x)"; exit 1; fi
export PATH=$R/xpacks/.bin:$PATH
OUT=$R/build/agy-bt-$B-$ISA; ELF=$OUT/agy-shlib-$ISA.elf; LOG=$OUT/agy-brd.log

if [ "$MODE" != reset ]; then
  PRE=agy-$ISA; OPT=
  [ $B = weact ] && { [ $ISA = arm ] && PRE=agy-weact-arm || OPT=-DBOARD_PROFILE=weact-rp2350; }
  mkdir -p "$OUT"
  ( cd agy-shlib && cmake --preset $PRE -B "$OUT" -DAGY_BOARD_TEST=ON $OPT && cmake --build "$OUT" -j4 ) > "$LOG" 2>&1 ||
    { echo "BUILD FAILED, see $LOG"; grep -iE 'error' "$LOG" | head -5; exit 1; }
  if grep -q 'not built on the pinned commit' "$LOG"; then
    echo "build/xpacks is an old clone: this build is not valid (move build/xpacks away and build again)"; exit 1; fi
  echo "built $(date +%T)"
fi
[ "$MODE" = build ] && exit 0

sym () { $NM "$ELF" | awk -v s=$1 '$3==s{print "0x"$1}'; }
P=$(sym agy_bt_pass); F=$(sym agy_bt_fail); D=$(sym agy_bt_done)
[ -n "$P" ] && [ -n "$F" ] && [ -n "$D" ] || { echo "no board test in $ELF"; exit 1; }
pgrep -f "openocd.*$V" >/dev/null && { echo "an openocd already runs on this probe"; exit 1; }
ocd () { openocd -f interface/cmsis-dap.cfg -c "cmsis-dap vid_pid $V" -c "cmsis-dap quirk $QUIRK" -c "adapter speed ${SPEED:-2000}" \
  -c "set FLASHSIZE $SIZE" -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" "$@"; }
rescue () { ocd -c "set RESCUE 1" -f target/rp2350.cfg -c "init; shutdown" >/dev/null 2>&1; }
both () { ocd -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" -f target/rp2350.cfg -c init "$@" -c shutdown; }

if [ "$MODE" = reset ]; then
  if [ $ISA = arm ]; then ocd -f target/rp2350.cfg -c init -c "reset run" -c shutdown >/dev/null 2>&1
  else rescue; both -c "targets rp2350.cm0; halt" -c "reset init" -c "reset run" >/dev/null 2>&1; fi
  echo "restarted $(date +%T)"
else
  rescue
  N=$(both -c "targets rp2350.cm0; halt" -c "flash probe 0" -c "flash info 0" 2>&1 | grep -cE '^\s*#\s*[0-9]+: 0x')
  [ "$N" = $SECT ] || { echo "flash sectors: $N, expected $SECT: another board, or no connection"; exit 1; }
  for t in 1 2 3; do SPEED=$((t > 1 ? 500 : 1000)); rescue
    both -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
      -c "reset init" -c "program $ELF verify" -c "reset run" > "$LOG" 2>&1
    cp "$LOG" "$LOG.try$t"
    grep -q "Verified OK" "$LOG" && break; done; unset SPEED
  grep -q "Verified OK" "$LOG" || { echo "FLASH FAILED, see $LOG"; exit 1; }
  echo "flashed $(date +%T)"
fi

# words <address> <n>: n words of memory in hex
words () { local a=$1 n=$2 i
  if [ $ISA = arm ]; then ocd -f target/rp2350.cfg -c init -c "echo \"W [read_memory $a 32 $n]\"" -c shutdown 2>&1 | sed -n 's/^W //p' | tr ' ' '\n' | sed 's/^0x//'
  else for ((i = 0; i < n; i += 3)); do
    VIDPID="$V" PASS=$(printf 0x%x $((a+4*i))) FAIL=$(printf 0x%x $((a+4*i+4))) SKIP=$(printf 0x%x $((a+4*i+8))) \
      openocd -f "$RV" 2>&1 | sed -n 's/^R //p' | tr ' ' '\n'; done; fi; }
# The text may start at any address: on Arm it is read as bytes.
bytes4 () { if [ $ISA = arm ]; then ocd -f target/rp2350.cfg -c init -c "echo \"W [read_memory $1 8 60]\"" -c shutdown 2>&1 |
    sed -n 's/^W //p' | python3 -c 'import sys
b=[int(x,0) for x in sys.stdin.read().split()]
for i in range(0,len(b),4): print("%08x" % int.from_bytes(bytes(b[i:i+4]),"little"))'; else words $1 15; fi; }
text () { bytes4 $1 | python3 -c 'import sys
print(b"".join(int(x,16).to_bytes(4,"little") for x in sys.stdin.read().split()).split(b"\0")[0].decode(errors="replace"))'; }
if [ $ISA = arm ]; then
  three () { ocd -f target/rp2350.cfg -c init -c "echo [format {R %d %d %d} [read_memory $P 32 1] [read_memory $F 32 1] [read_memory $D 32 1]]" -c shutdown 2>&1 | sed -n 's/^R //p'; }
else
  three () { VIDPID="$V" PASS=$P FAIL=$F SKIP=$D openocd -f "$RV" 2>&1 | sed -n 's/^R //p' | { read -r a b c && echo $((16#$a)) $((16#$b)) $((16#$c)); }; }
fi
# Until the end, or until nothing has changed for 90 s.
same=0; last=
while [ $same -lt 15 ]; do sleep 6; read -r p f d <<< "$(three)"
  echo "$(date +%T) passed ${p:-?} failed ${f:-?}"; [ "$d" = 1 ] && break
  [ "$p/$f" = "$last" ] && same=$((same + 1)) || same=0; last=$p/$f; done
echo "last check: $(text $(sym agy_bt_current))"
[ "$d" = 1 ] || { echo "NOT FINISHED: $B $ISA"; exit 1; }
[ "$f" = 0 ] || echo "first fail: $(text $(sym agy_bt_first_fail))"
for ((k = 1; k < f && k < 6; k++)); do echo "also failed: $(text $(printf 0x%x $(($(sym agy_bt_fails) + 64 * k))))"; done
L=$((16#$(words $(sym agy_bt_sram_lost) 1 | head -1))); [ $L = 0 ] || echo "SRAM lost: $(((L ^ 0x80000000) - 0x80000000)) B"
[ "$f" = 0 ] || echo "its app returned: $((16#$(words $(sym agy_bt_fail_rc) 1 | head -1)))"
echo "main stack never used: $((16#$(words $(sym agy_bt_stack_left) 1 | head -1))) B"
echo "FINAL $B $ISA: $p passed, $f failed"; [ "$f" = 0 ]
