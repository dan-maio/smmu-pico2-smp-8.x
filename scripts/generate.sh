#!/bin/bash
# generate.sh - regenerate the mmu-pico2 project for the Pico 2 (RP2350A,
# 4 MB flash) or the WeAct RP2350B (16 MB flash), no PSRAM, following
# README.md sections 1-7 (--board pico2, the default, or --board weact):
#   1. the project itself, cloned from https://github.com/dan-maio/smmu-pico2
#      (branch main, or the commit REV);
#   2. xpm install: the pinned xPack compilers and OpenOCD (package.json);
#   3. scripts/clone-deps.sh: µOS++ 8.1 (smp-development-8.1) and SCL
#      cloned from https://github.com/dan-maio at the pinned commits, the
#      at the pinned commits (the patches/ folder is history, not applied);
#   4. the test apps and both images of the board (ARM and RISC-V roots;
#      presets arm/riscv or weact-arm/weact-riscv, profile os_config.json or
#      os_config-weact-rp2350.json), configured as `shell.sh --all` does,
#      plus the user-mode test apps;
#   5. the Linux host gate;
#   6. only with --flash ROOT: flash the board with OpenOCD, the commands
#      shell.sh runs (README 7.2): a rescue reset, the board's flash size
#      checked (4 MB Pico 2, 16 MB WeAct: never the other board), then halt
#      Core 0, both cores Arm, program + verify, reset run;
#   7. then the shell on the board's UART (`shell.sh --attach`, `--mux` or
#      `--test`: they join the running board, no rebuild); --no-shell skips it.
# Every command is traced (time-stamped) into $OUT/generate.log, the OpenOCD
# output into $OUT/flash.log; the shell of step 7 stays on the terminal.
#
# Usage: generate.sh [--board pico2|weact] [--flash arm|riscv [--mux | --test | --no-shell]]
#        (env: OUT, URL, REV)
#   --mux   one window per app (mux.py);  --test   the automatic UART tests
set -euo pipefail
OUT=${OUT:-/tmp/mmu-pico2-gen}
URL=${URL:-https://github.com/dan-maio/smmu-pico2.git}
REV=${REV:-main}
P=$OUT/mmu-pico2
BOARD=pico2; FLASH=""; SHELL_OPT="--attach"
while [ $# -gt 0 ]; do
  case $1 in
    --board) BOARD=${2:?--board pico2|weact}; shift ;;
    --flash) FLASH=${2:?--flash arm|riscv}; shift ;;
    --mux|--test) SHELL_OPT=$1 ;;
    --no-shell) SHELL_OPT="" ;;
    *) echo "usage: $0 [--board pico2|weact] [--flash arm|riscv [--mux|--test|--no-shell]]"; exit 2 ;;
  esac; shift
done
case $BOARD in   # the profile, the preset prefix, the flash size
  pico2) PROFILE=pico2;        PFX="";       FLASHSIZE=0x400000 ;;
  weact) PROFILE=weact-rp2350; PFX="weact-"; FLASHSIZE=0x1000000 ;;
  *) echo "--board pico2|weact"; exit 2 ;;
esac
mkdir -p "$OUT"
exec 3>&1 4>&2                       # the terminal, for the shell of step 7
exec > >(tee "$OUT/generate.log") 2>&1
PS4='+ [$(date +%T)] '
set -x

# --- 0. The machine ----------------------------------------------------------
uname -srm
git --version; cmake --version | head -1; ninja --version
make --version | head -1; python3 --version; node --version; xpm --version

# --- 1. The project, from GitHub ---------------------------------------------
rm -rf "$P"
git clone "$URL" "$P"
cd "$P"
git checkout -q "$REV"
git log -1 --format='%h %ad %s' --date=short

# --- 2. Tools: xPack compilers + OpenOCD (README 3) -------------------------
xpm install
ls -l xpacks/.bin | grep -E 'arm-none-eabi-gcc$|riscv-none-elf-gcc$|openocd$'
export PATH="$P/xpacks/.bin:$PATH"
arm-none-eabi-gcc --version | head -1; riscv-none-elf-gcc --version | head -1

# --- 3. µOS++ and SCL from GitHub, at the pinned commits (README 4) -------
scripts/clone-deps.sh

# --- 4. Test apps and the board's two images (README 6-7, shell.sh --all) ---
T=tests/rp2350-unix-mixt
EXTRA=""
for d in bigcpp guard files uosapi cppeh cppdemo; do
  make -s -C "$T/$d"
  for f in "$P/$T/$d"/*.elf "$P/$T/$d"/*.lib; do
    [ -e "$f" ] && EXTRA="${EXTRA:+$EXTRA;}$f"
  done
done
for f in libs/eh-cppeh-ehx-arm.elf libs/eh-cppeh-ehx-riscv.elf libs/cppeh-arm.lib \
         libs/cppeh-riscv.lib libs/ehx-arm.lib libs/ehx-riscv.lib; do
  make -s -C "$T/$(dirname $f)"
  EXTRA="$EXTRA;$P/$T/$f"
done
for root in arm riscv; do
  cmake --preset $PFX$root -DBOARD_PROFILE=$PROFILE -DSYS_KHZ=250000 -DSD_SPI_MHZ=12 \
    -DSD_PIO_SDIO=0 -DINTERACTIVE_SHELL=ON -DAPPS=all -DEXTRA_APPS="$EXTRA"
  cmake --build --preset $PFX$root
done
arm-none-eabi-size build/${PFX}arm/rp2350-unix-lite.elf
riscv-none-elf-size build/${PFX}riscv/rp2350-unix-mixt-rv.elf

# --- 5. Linux host gate -------------------------------------------------------
make -C $T/host test

# --- 6. Flash (only with --flash), as shell.sh does --------------------------
if [ -n "$FLASH" ]; then
  case $FLASH in
    arm)   ELF=$P/build/${PFX}arm/rp2350-unix-lite.elf ;;
    riscv) ELF=$P/build/${PFX}riscv/rp2350-unix-mixt-rv.elf ;;
    *) echo "--flash arm|riscv"; exit 2 ;;
  esac
  OCD=(openocd -f interface/cmsis-dap.cfg -c "cmsis-dap vid_pid 0x2e8a 0x000c"
       -c "adapter speed 2000" -c "set FLASHSIZE $FLASHSIZE"
       -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled")
  # 6a. rescue reset: the chip back to its boot ROM, whatever it ran
  "${OCD[@]}" -c "set RESCUE 1" -f target/rp2350.cfg -c "init; shutdown" || true
  # 6b. the board's flash size (4 KB sectors): the image must be for this board
  SECTORS=$("${OCD[@]}" -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" -f target/rp2350.cfg \
    -c "init" -c "targets rp2350.cm0; halt" -c "flash probe 0" -c "flash info 0" -c "shutdown" 2>&1 |
    grep -cE "^\s*#\s*[0-9]+: 0x" || true)
  [ $((SECTORS * 4096)) = $((FLASHSIZE)) ] ||
    { echo "WRONG BOARD: $SECTORS sectors of 4 KB, $BOARD has $((FLASHSIZE / 4096))"; exit 1; }
  # 6c. halt Core 0, ARCHSEL = 0 (both cores Arm), pulse Core 1's reset,
  #     program + verify, reset run. Success is "Verified OK": a RISC-V image
  #     takes the Arm debug ports away after the reset and OpenOCD exits 1.
  "${OCD[@]}" -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" -f target/rp2350.cfg \
    -c "init" \
    -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
    -c "reset init" -c "program $ELF verify" -c "reset run" -c "shutdown" \
    > "$OUT/flash.log" 2>&1 || true
  grep -q "Verified OK" "$OUT/flash.log" || { cat "$OUT/flash.log"; echo "FLASH FAILED"; exit 1; }
  echo "flashed: $ELF"

  # --- 7. The shell on the board's UART (the boot self-test, then the prompt) -
  if [ -n "$SHELL_OPT" ]; then
    ./shell.sh --board $PROFILE $SHELL_OPT 1>&3 2>&4
  fi
fi

set +x
echo "DONE ($BOARD): $P (images: build/${PFX}arm/rp2350-unix-lite.elf, build/${PFX}riscv/rp2350-unix-mixt-rv.elf)"
echo "Flash + shell: $0 --board $BOARD --flash arm|riscv [--mux|--test|--no-shell]"
