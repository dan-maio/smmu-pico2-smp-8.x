#!/bin/bash
# brd.sh <pizero|weact|pico2> <arm|riscv>: build like shell.sh --all, check the flash
# size, flash over SWD (3 tries), poll the boot self-test counters until they
# settle. Never opens the serial port.
#   BUILDONLY=1  only build (no flash, no poll).
#   NOFLASH=1  only poll (no build, no flash). Otherwise it always builds: make
#   and cmake rebuild only what changed, so the image never holds stale apps.
# The project: REPO=<folder> if given, else the one the current folder is in,
# else the one this script is in. None of them: it stops, it never guesses.
set -u
BOARD=$1; ISA=$2
D=$(dirname "$(readlink -f "$0")")
case $BOARD in
  pizero) KIND=psram; VIDPID="0x0416 0x5951"; PFX=""
          CFG=(-DSYS_KHZ=250000 -DSD_SPI_MHZ=42)
          APPS_DIRS="calc oper guard files tpc tpc-split cppdemo cppeh uosapi fmap big libs bigcpp"; FS=0x1000000 ;;
  weact)  KIND=nopsram; VIDPID="0x2e8a 0x000c"; PFX="weact-"
          CFG=(-DBOARD_PROFILE=weact-rp2350 -DSYS_KHZ=250000 -DSD_SPI_MHZ=12)
          APPS_DIRS="bigcpp guard files uosapi cppeh cppdemo"
          APPS_FILES="libs/eh-cppeh-ehx-arm.elf libs/eh-cppeh-ehx-riscv.elf libs/cppeh-arm.lib libs/cppeh-riscv.lib libs/ehx-arm.lib libs/ehx-riscv.lib"; FS=0x1000000 ;;
  pico2)  KIND=nopsram; VIDPID="0x2e8a 0x000c"; PFX=""
          CFG=(-DBOARD_PROFILE=pico2 -DSYS_KHZ=250000 -DSD_SPI_MHZ=12)
          APPS_DIRS="bigcpp guard files uosapi cppeh cppdemo"
          APPS_FILES="libs/eh-cppeh-ehx-arm.elf libs/eh-cppeh-ehx-riscv.elf libs/cppeh-arm.lib libs/cppeh-riscv.lib libs/ehx-arm.lib libs/ehx-riscv.lib"; FS=0x400000 ;; # 4 MB flash
  *) echo "board: pizero|weact|pico2"; exit 1 ;;
esac
# The top folder of the project that holds folder $1 (nothing if none does).
project () {
  local d
  d=$(cd "$1" 2>/dev/null && pwd -P) || return 1
  while [ "$d" != / ]; do
    [ -f "$d/CMakePresets.json" ] && [ -d "$d/tests/rp2350-unix-mixt" ] && { echo "$d"; return 0; }
    d=$(dirname "$d")
  done
  return 1
}
if [ -n "${REPO:-}" ]; then Q=$(project "$REPO") || { echo "REPO=$REPO is not a project"; exit 1; }
else Q=$(project "$PWD") || Q=$(project "$D") || { echo "no project here: start it inside one, or give REPO=<folder>"; exit 1; }; fi
# Only the no-PSRAM project (Pico 2, WeAct) has the WeAct's profile.
if [ -f "$Q/os_config-weact-rp2350.json" ]; then HAS=nopsram; else HAS=psram; fi
[ $HAS = $KIND ] || { echo "WRONG PROJECT for $BOARD: $Q"; exit 1; }
echo "project: $Q"
cd "$Q" || exit 1
export PATH=$Q/xpacks/.bin:$PATH
if [ -z "${NOFLASH:-}" ]; then
  # As shell.sh: the apps' Makefiles need the µOS++ clones before CMake runs.
  [ -f build/xpacks/@micro-os-plus/micro-os-plus-iii/CMakeLists.txt ] || scripts/clone-deps.sh || exit 1
  EXTRA=""
  for d in $APPS_DIRS; do
    make -s -C tests/rp2350-unix-mixt/$d || exit 1
    for f in $Q/tests/rp2350-unix-mixt/$d/*.elf $Q/tests/rp2350-unix-mixt/$d/*.lib; do
      [ -e "$f" ] && EXTRA="${EXTRA:+$EXTRA;}$f"
    done
  done
  for f in ${APPS_FILES:-}; do # single files (libs/ is too big for these boards)
    make -s -C $Q/tests/rp2350-unix-mixt/$(dirname $f) || exit 1
    EXTRA="$EXTRA;$Q/tests/rp2350-unix-mixt/$f"
  done
  cmake --preset ${PFX}$ISA "${CFG[@]}" -DSD_PIO_SDIO=0 -DINTERACTIVE_SHELL=ON -DAPPS=all \
    -DEXTRA_APPS="$EXTRA" >/dev/null || exit 1
  cmake --build --preset ${PFX}$ISA >/dev/null || { echo BUILD FAILED; exit 1; }
  [ -n "${BUILDONLY:-}" ] && { echo "BUILT $BOARD $ISA"; exit 0; }
fi
if [ $ISA = arm ]; then ELF=build/${PFX}arm/rp2350-unix-lite.elf; NM=arm-none-eabi-nm
else ELF=build/${PFX}riscv/rp2350-unix-mixt-rv.elf; NM=riscv-none-elf-nm; fi
sym () { $NM -C $ELF | awk -v s="$1" '$3==s {print "0x"$1; exit}'; }
PASS=$(sym s_pass); FAIL=$(sym s_fail); SKIP=$(sym s_skip)
echo "elf $ELF pass@$PASS fail@$FAIL skip@$SKIP"
ocd () { openocd -f interface/cmsis-dap.cfg -c "cmsis-dap vid_pid $VIDPID" -c "adapter speed ${SPEED:-2000}" \
  -c "set FLASHSIZE $FS" -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" "$@"; }
if [ -z "${NOFLASH:-}" ]; then
  # The flash size first: never flash a board that is not the one meant.
  N=0
  for t in 1 2 3; do
    ocd -c "set RESCUE 1" -f target/rp2350.cfg -c "init; shutdown" >/dev/null 2>&1
    N=$(ocd -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" -f target/rp2350.cfg -c init -c "targets rp2350.cm0; halt" \
      -c "flash probe 0" -c "flash info 0" -c shutdown 2>&1 | grep -cE "^\s*#\s*[0-9]+: 0x")
    [ $((N*4096)) = $((FS)) ] && break
  done
  echo "flash: $N sectors of 4 KB"
  [ $((N*4096)) = $((FS)) ] || { echo "WRONG BOARD ($N sectors for $FS)"; exit 1; }
  LOG=$(mktemp /tmp/brd-ocd.XXXX)
  for t in 1 2 3; do # the probe sometimes answers out of step: again, slower
    SPEED=$((t > 1 ? 500 : 1000))
    ocd -c "set RESCUE 1" -f target/rp2350.cfg -c "init; shutdown" >/dev/null 2>&1
    ocd -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" -f target/rp2350.cfg -c init \
      -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
      -c "reset init" -c "program $ELF verify" -c "reset run" -c shutdown >$LOG 2>&1
    grep -q "Verified OK" $LOG && break
  done
  unset SPEED
  grep -q "Verified OK" $LOG || { echo FLASH FAILED; grep Error $LOG | tail -3; rm -f $LOG; exit 1; }
  rm -f $LOG
  echo "flashed $(date +%T)"
fi
rd () {
  if [ $ISA = arm ]; then
    ocd -f target/rp2350.cfg -c init -c "echo [format {R %08x %08x %08x} [read_memory $PASS 32 1] [read_memory $FAIL 32 1] [read_memory $SKIP 32 1]]" -c shutdown 2>&1 | grep "^R "
  else
    VIDPID="$VIDPID" PASS=$PASS FAIL=$FAIL SKIP=$SKIP openocd -f $D/rvread.tcl 2>&1 | grep "^R "
  fi
}
last=""; same=0; zero=0
for i in $(seq 1 90); do
  sleep 10
  r=$(rd); [ -z "$r" ] && { echo "$(date +%T) no read"; continue; }
  set -- $r; p=$((16#$2)); f=$((16#$3)); s=$((16#$4))
  if [ $p = 0 ] && [ $f = 0 ]; then
    zero=$((zero+1)); echo "$(date +%T) zero read"
    # still 0 a minute after flashing: stuck at boot, a reset starts it
    [ $zero = 6 ] && [ -z "$last" ] && { ocd -f target/rp2350.cfg -c init -c "reset run" -c shutdown >/dev/null 2>&1; echo "reset"; }
    continue
  fi
  echo "$(date +%T) pass=$p fail=$f skip=$s"
  if [ "$p/$f/$s" = "$last" ]; then same=$((same+1)); else same=0; last="$p/$f/$s"; fi
  [ $same -ge 15 ] && break
done
echo "FINAL $BOARD $ISA: $(echo $last | tr / ' ' | awk '{print "pass="$1" fail="$2" skip="$3}')"
