#!/bin/bash
# Make the UEFI build checkouts of unixnu.lock under UNIXNU_RESEARCH (default ~/Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research),
# as piano-uefi's tools/setup-deps.sh does, plus this repository's deltas. Shallow and sparse; safe to rerun.
#   Mu-Silicium-piano/                 Mu-Silicium e51cd877 + Common/Mu, Mu_OEM_Sample, Silicium-ACPI, openssl (no Mu_Basecore:
#                                      UniXNU's edk2 feed is the same commit)
#   Mu-Silicium-piano/Binaries/        Device-Binaries a1501e0c, sparse: dodge/MdeModulePkg + the dodge QcomPkg references
#   piano-uefi-UniXNU-piano/           worktree of piano-uefi 31545f9 (pinned commit) + firmware/patches/*.patch
#   UniXNU/                            + firmware/patches/unixnu/*.patch (the UniXNUPkg the FD builds)
#   links: Platforms/Xiaomi/pianoPkg, Resources/Configs/piano.toml, Binaries/piano, Resources/MuPatches/piano-mu-basecore.patch
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
R=${UNIXNU_RESEARCH:-$D/unixnu-research}
pin() {
  python3 - "$D/configs/unixnu.lock" "$1" "$2" <<'PY'
import sys
try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib
with open(sys.argv[1], encoding='utf-8') as lock:
    print(tomllib.loads(lock.read())['pin'][sys.argv[2]][sys.argv[3]])
PY
}
M=$R/Mu-Silicium-piano
if [ ! -d "$M/.git" ]; then
  url=$(pin Mu-Silicium git)
  commit=$(pin Mu-Silicium commit)
  git init -q "$M"
  git -C "$M" remote add origin "$url"
  git -C "$M" fetch -q --depth 1 origin "$commit"
  git -C "$M" checkout -q FETCH_HEAD
fi
git -C "$M" submodule update -q --init --recursive --depth 1 -- Mu_Basecore Common/Mu Common/Mu_OEM_Sample Silicium-ACPI Silicon/Silicium/OpensslPkg/Library/OpensslLib/openssl
B=$M/Binaries
if [ ! -d "$B/.git" ]; then
  url=$(pin Device-Binaries git)
  commit=$(pin Device-Binaries commit)
  mkdir -p "$B"
  git -C "$B" init -q
  git -C "$B" remote add origin "$url"
  git -C "$B" sparse-checkout set --no-cone /dodge/MdeModulePkg/ /dodge/QcomPkg/Drivers/SPMIDxe/ /dodge/QcomPkg/Drivers/ButtonsDxe/ \
    /dodge/QcomPkg/Drivers/UsbConfigDxe/ /dodge/QcomPkg/Drivers/UsbMsdDxe/ /dodge/QcomPkg/Drivers/PmicDxe/ /dodge/QcomPkg/Drivers/QcomChargerDxe/
  git -C "$B" fetch -q --depth 1 --filter=blob:none origin "$commit"
  git -C "$B" checkout -q FETCH_HEAD
fi
verify_pin() {
  local repo="$1" name="$2" warn_only="${3:-0}" want got
  [ -e "$repo/.git" ] || { echo "missing git checkout: $repo" >&2; exit 1; }
  want=$(pin "$name" commit)
  got=$(git -C "$repo" rev-parse HEAD)
  if [ "$got" != "$want" ]; then
    if [ "$warn_only" = "1" ]; then
      echo "warning: $name at $repo is $got (lock expects $want); leaving checkout untouched" >&2
    else
      echo "pin mismatch for $name at $repo: HEAD=$got lock=$want" >&2
      exit 1
    fi
  fi
}
P=$R/piano-uefi-UniXNU-piano
piano_commit=$(pin piano-uefi commit)
if [ ! -d "$P" ]; then
  if [ ! -d "$R/piano-uefi/.git" ]; then
    url=$(pin piano-uefi git)
    git init -q "$R/piano-uefi"
    git -C "$R/piano-uefi" remote add origin "$url"
  fi
  if ! git -C "$R/piano-uefi" cat-file -e "${piano_commit}^{commit}" 2>/dev/null; then
    git -C "$R/piano-uefi" fetch -q --depth 1 origin "$piano_commit" || git -C "$R/piano-uefi" fetch -q origin
  fi
  git -C "$R/piano-uefi" worktree add -q --detach "$P" "$piano_commit"
fi
verify_pin "$M" Mu-Silicium
verify_pin "$B" Device-Binaries
verify_pin "$P" piano-uefi
verify_pin "$R/UniXNU" UniXNU 1
apply_queue() {
  local repo="$1"; shift
  [ -e "$repo/.git" ] || { echo "missing git checkout: $repo" >&2; exit 1; }
  git -C "$repo" checkout -- .
  git -C "$repo" clean -fd -e Binaries -e Platforms -e Resources -e Build -e out -e build -e Conf -e .pytool >/dev/null
  for p in "$@"; do
    [ -f "$p" ] || continue
    git -C "$repo" apply "$p"
  done
}
# pianoPkg deltas (UniXNULib map, linear GOP, skip ESP loader, v6.2 coverkbd, v6 keypad, quiet fastboot banner).
apply_queue "$P" "$D"/firmware/patches/*.patch
# Mu-Silicium deltas (SEC entry-arg HOB, keypad ConIn marker, quiet boot logo without bottom-center prompt).
apply_queue "$M" "$D"/firmware/patches/mu-silicium/*.patch
# UniXNU core deltas (RAM payload first, 13 GiB, PianoBootFlag, v6 multiboot splash, 4-item SilkMenu UI).
apply_queue "$R/UniXNU" "$D"/firmware/patches/unixnu/*.patch
mkdir -p "$M/Resources/MuPatches"
ln -sfn "$P/uefi/pianoPkg" "$M/Platforms/Xiaomi/pianoPkg"
ln -sfn "$P/uefi/piano.toml" "$M/Resources/Configs/piano.toml"
ln -sfn "$P/uefi/patches/mu-basecore.patch" "$M/Resources/MuPatches/piano-mu-basecore.patch"
[ -e "$B/piano" ] || ln -sfn "$P/uefi/Binaries/piano" "$B/piano"
[ -d "$R/uefi-sheng/BootShim" ] || { echo "need uefi-sheng $(pin uefi-sheng commit) for UniXNU's BootShim.S at $R/uefi-sheng" >&2; exit 1; }
echo "UEFI checkouts ready under $R"
