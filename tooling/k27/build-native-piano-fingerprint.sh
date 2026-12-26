#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the boot-arg gated PianoFingerprint kext and verify the target imports.
# PIANO_K27_TREE, K27_OBJ, K27_KERNEL and CXX can be supplied by the caller.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-tree.sh"
P=$D/drivers/PianoFingerprint
O=$D/out/native-kexts/PianoFingerprint
mkdir -p "$O/host-tests"

"${CXX:-clang++}" -std=c++17 -Wall -Wextra -Werror "$P/tests/fingerprint_host.cpp" -o "$O/host-tests/fingerprint_host"
"$O/host-tests/fingerprint_host"

python3 "$D/tooling/k27/build-native-kext.py" PianoFingerprint \
    "$P/PianoFingerprint.cpp" "$P/PianoFingerprintUserClient.cpp" \
    "$P/PianoFingerprintQtee.cpp" "$P/PianoFingerprintStorage.cpp" \
    "$D/drivers/PianoPower/QcomRpmh.c" "$D/tooling/k27/NativeKextGlue.cpp" \
    -I "$P" -I "$PIANO_K27_TREE/out/k27/xnu/osfmk" -I "$PIANO_K27_TREE/out/x12377/storage-abi/include" \
    --obj "${K27_OBJ:-k27-native-obj}"

if [ -z "${K27_KERNEL:-}" ]; then
    for cand in "$PIANO_K27_TREE/out/k27/xnu/kernel.development.t8112" \
                "$PIANO_K27_TREE/out/k27/kernel.macho" \
                "$PIANO_K27_TREE/kernel.macho"; do
        if [ -f "$cand" ]; then
            K27_KERNEL="$cand"
            break
        fi
    done
fi
if [ -n "${K27_KERNEL:-}" ]; then
    # PianoA830 exports the shared SCM and DRV-2 lock words.
    python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$K27_KERNEL" \
        --library-prefix _sm8750_scm_owner --library-prefix _sm8750_rpmh_drv2_owner
fi
