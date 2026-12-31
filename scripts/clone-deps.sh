#!/usr/bin/env bash
# clone-deps.sh - fetch the µOS++ IIIe SMP packages this project builds on,
# micro-os style: each one a git clone under
#
#     <build>/xpacks/@micro-os-plus/<package>
#
# (the folder `xpm run link-deps` fills in the micro-os-plus-iii-suite tests),
# consumed by CMake as INTERFACE libraries (micro-os-plus::iii, ::cortexm-rp2350,
# ::soc-rp2350, ::riscv). Only the packages the two roots need are cloned.
#
# This tree builds on µOS++ 8.1: the branches smp-development-8.1 of the
# kernel and the two ports (dan-maio's micro-os-plus-iii-suite, branch
# smp-development-8.1, pins the same commits).
#
# Then the kernel gets the local patches in patches/micro-os-plus-iii/
# (0007 to 0009: context-switch hooks, Core 1's mscratch, the weak C++
# exception globals), the RISC-V port those in
# patches/micro-os-plus-iii-riscv/ and the Cortex-M port the one in
# patches/micro-os-plus-iii-cortexm/ (user mode), applied with
# `git am` on a local branch, so `git log` in the clone shows them. The
# CMake configure runs this script, so the patches are applied at each build
# (a patch added to patches/ makes the next build configure again).
#
# The patches in the merged/ folders (kernel 0001 to 0006, Cortex-M port
# 0002) are history: the pinned commits hold them, they are not applied.
#
# It also clones SCL, the Shared-Code Loader (its scl::reloc loads the .ELF
# apps, docs/cpp_apps_design.md), into
#
#     <build>/xpacks/@dan-maio/SCL-shared-new
#
# at a commit that already holds this project's SCL and common-elf-reader
# changes (patches/SCL-shared-new/ and patches/elf32_read_parse-new/ are
# history: on SCL's master since 30 December 2026, not applied).
#
# Usage:
#   scripts/clone-deps.sh [build-folder]       (default: build)
#
# Re-running it is safe: a package already cloned is left alone, and the
# patches are not applied twice. To start over, delete <build>/xpacks.
#
# Branches/URL can be overridden from the environment, e.g.
#   UOS_GIT_BASE=https://github.com/dan-maio UOS_KERNEL_BRANCH=smp scripts/clone-deps.sh

set -e

HERE=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${1:-build}
case "$BUILD" in
  /*) ;;
  *) BUILD="$HERE/$BUILD" ;;
esac
XP="$BUILD/xpacks/@micro-os-plus"

UOS_GIT_BASE=${UOS_GIT_BASE:-https://github.com/dan-maio}
UOS_KERNEL_BRANCH=${UOS_KERNEL_BRANCH:-smp-development-8.1}
UOS_CORTEXM_BRANCH=${UOS_CORTEXM_BRANCH:-smp-development-8.1}
UOS_RISCV_BRANCH=${UOS_RISCV_BRANCH:-smp-development-8.1}
UOS_RP2XXX_BRANCH=${UOS_RP2XXX_BRANCH:-smp}
SCL_GIT_BASE=${SCL_GIT_BASE:-$UOS_GIT_BASE}
SCL_BRANCH=${SCL_BRANCH:-master}
# The commits used, not the branch tips (a tip moves, the build must not):
# the µOS++ ones are those dan-maio's micro-os-plus-iii-suite (branch
# smp-development-8.1) pins; SCL's pins its common-elf-reader submodule at
# 6dce2509. Moving one means re-applying and re-testing the patches, and
# updating patches.md.
UOS_KERNEL_COMMIT=${UOS_KERNEL_COMMIT:-5ff903767d4707c2d5074d8234b5bcb93813e496}
UOS_CORTEXM_COMMIT=${UOS_CORTEXM_COMMIT:-0d0ff0e550f97d590ee6150d56fd480b80217662}
UOS_RISCV_COMMIT=${UOS_RISCV_COMMIT:-f8b79200761b01334a708872a8c6e4ab635ac077}
UOS_RP2XXX_COMMIT=${UOS_RP2XXX_COMMIT:-45fb301bbc4885b80918575db2a9d7ab5a1e2421}
SCL_COMMIT=${SCL_COMMIT:-4605693c2ef8615ba20621703733553cc36f5e56}

# The local branch the kernel patches are committed on.
LOCAL_BRANCH=tlb-smmu-local

clone() { # <repo> <branch> <commit> [<base-url> [<parent-folder>]]
  base=${4:-$UOS_GIT_BASE}
  dest="${5:-$XP}/$1"
  if [ -d "$dest/.git" ]; then
    echo "==> $1: already cloned ($(git -C "$dest" rev-parse --abbrev-ref HEAD) $(git -C "$dest" rev-parse --short HEAD))"
    git -C "$dest" merge-base --is-ancestor "$3" HEAD 2>/dev/null ||
      echo "WARNING: $1 is not built on the pinned commit $3 (delete $BUILD/xpacks and re-run)" >&2
    return
  fi
  echo "==> $1: cloning $base/$1.git ($2 at ${3%"${3#????????}"})"
  # --recurse-submodules: SCL's common-elf-reader is a submodule.
  git clone --recurse-submodules --branch "$2" "$base/$1.git" "$dest"
  git -C "$dest" checkout -q --detach "$3"
  git -C "$dest" submodule update -q --init --recursive
}

patch_clone() { # <clone-folder> <patches-folder> <what, for messages>
  # The patches not yet on the local branch (compared by subject), so a
  # clone patched by an earlier run gets only the new ones.
  local p subj todo=()
  local have=""
  if git -C "$1" rev-parse --verify -q "refs/heads/$LOCAL_BRANCH" >/dev/null; then
    have=$(git -C "$1" log --format=%s "$LOCAL_BRANCH")
  fi
  for p in "$2"/*.patch; do
    subj=$(git -C "$1" mailinfo /dev/null /dev/null <"$p" | sed -n 's/^Subject: //p')
    printf '%s\n' "$have" | grep -qxF -- "$subj" || todo+=("$p")
  done
  if [ ${#todo[@]} -eq 0 ]; then
    echo "==> $3: patches already on branch $LOCAL_BRANCH"
    return
  fi
  local created=0
  if [ -z "$have" ]; then
    git -C "$1" switch -c "$LOCAL_BRANCH"
    created=1
  else
    git -C "$1" switch -q "$LOCAL_BRANCH"
  fi
  echo "==> $3: applying ${#todo[@]} patch(es) from $2 on branch $LOCAL_BRANCH"
  if ! git -C "$1" am "${todo[@]}"; then
    git -C "$1" am --abort || true
    if [ $created -eq 1 ]; then
      git -C "$1" switch -q -
      git -C "$1" branch -D "$LOCAL_BRANCH"
    fi
    echo "ERROR: the patches in $2 do not apply" >&2
    exit 1
  fi
}

mkdir -p "$XP"
clone micro-os-plus-iii                "$UOS_KERNEL_BRANCH"  "$UOS_KERNEL_COMMIT"
clone micro-os-plus-iii-cortexm        "$UOS_CORTEXM_BRANCH" "$UOS_CORTEXM_COMMIT"
clone micro-os-plus-iii-riscv          "$UOS_RISCV_BRANCH"   "$UOS_RISCV_COMMIT"
clone micro-os-plus-iii-devices-rp2xxx "$UOS_RP2XXX_BRANCH"  "$UOS_RP2XXX_COMMIT"

# --- SCL (the .ELF app loader) -----------------------------------------------
SCL_XP="$BUILD/xpacks/@dan-maio"
mkdir -p "$SCL_XP"
clone SCL-shared-new "$SCL_BRANCH" "$SCL_COMMIT" "$SCL_GIT_BASE" "$SCL_XP"
# A clone made before submodules were fetched: fetch them now (only then:
# an update would move a patched submodule back to its recorded commit).
[ -e "$SCL_XP/SCL-shared-new/common-elf-reader/.git" ] ||
  git -C "$SCL_XP/SCL-shared-new" submodule update --init --recursive

# --- Local patches ------------------------------------------------------------
patch_clone "$XP/micro-os-plus-iii" "$HERE/patches/micro-os-plus-iii" micro-os-plus-iii
patch_clone "$XP/micro-os-plus-iii-riscv" "$HERE/patches/micro-os-plus-iii-riscv" micro-os-plus-iii-riscv
patch_clone "$XP/micro-os-plus-iii-cortexm" "$HERE/patches/micro-os-plus-iii-cortexm" micro-os-plus-iii-cortexm

echo
echo "Done. Packages in $BUILD/xpacks:"
for d in "$XP"/*/ "$SCL_XP"/*/; do
  printf '  %-36s %s\n' "$(basename "$d")" "$(git -C "$d" log -1 --format='%h %s')"
done
