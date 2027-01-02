#!/bin/bash
# Build drivers/PianoDp (SM8750 USB-C DisplayPort Alt Mode: D1 survey, D2 port events,
# Phase B QMP/DISPCC/mdss_dp0 AUX+EDID+LinkTrain bringup, Phase C DPU12 external pipe & scanout)
# as a k27 native kext with full ASan/UBSan host tests, deterministic QMP table check,
# dual-track store-free audit on all 12 pure model headers, <= 2048 B kext frame guard, and import check.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
P=$D/drivers/PianoDp; O=$D/out/native-kexts/PianoDp
INC=(-I "$P" -I "$D/drivers/PianoDpu" -I "$D/drivers/PianoUsbHost" -I "$D/drivers/PianoDwc3" -I "$D/drivers/include" -I "$O/gen")
mkdir -p "$O/host-tests" "$O/gen"
python3 "$D/tooling/dp/dp-phy-tables.py" check "$D/data/dp" >&2
python3 "$D/tooling/dp/dp-phy-tables.py" header "$D/data/dp" "$O/gen/DpQmpTables.h"
HOST_FLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
for t in dp_host dp_d0_host dp_d6_handoff_host dp_edid_aux_stress_host dp_phase_a_models_host dp_mmio_bringup_host; do
  "${CXX:-c++}" "${HOST_FLAGS[@]}" "${INC[@]}" "$P/tests/$t.cpp" -o "$O/host-tests/$t"
  "$O/host-tests/$t" || { echo "Error: PianoDp host tests failed ($t)" >&2; exit 1; }
done
# Dual-track store-free check (Pitfall 4): ALL 12 portable survey/model headers hold zero stores;
# runtime hardware writes live solely in DpMmioIo.h + PianoDp.cpp gated by piano-dp >= 2.
if grep -nE '"str|volatile[^;]*\*[^;]*[^=!<>]=[^=]' \
  "$P/DpHw.h" "$P/DpSurvey.h" "$P/DpPort.h" "$P/DpFake.h" \
  "$P/DpEdid.h" "$P/DpLinkTrain.h" "$P/DpExternalModes.h" "$P/DpHotplug.h" "$P/DpQmpPhy.h" \
  "$P/DpEdidQuirks.h" "$P/DpHdmiBranch.h" "$P/DpAudioSdp.h"; then
  echo "Error: a portable header has a store" >&2; exit 1
fi
CCC_OVERRIDE_OPTIONS="${CCC_OVERRIDE_OPTIONS:+$CCC_OVERRIDE_OPTIONS }+-Wframe-larger-than=2048 +-Werror=frame-larger-than" \
  python3 "$D/tooling/k27/build-native-kext.py" PianoDp "$P/PianoDp.cpp" "$D/tooling/k27/NativeKextGlue.cpp" "${INC[@]}" \
  --obj "${K27_OBJ:-k27-native-obj}"
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-${K27_TREE_TOP:-0066}-native.macho}
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix _piano_port_ --library-prefix _piano_adsp_ \
  --library-prefix _piano_qmp_combo_ --library-prefix _piano_dio4485_ | cut -c1-200 >&2
