#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
here="$(cd -- "$(dirname -- "$0")" && pwd)"
abi="$(cd -- "$here/.." && pwd)"
src="$abi/../../tooling/fingerprint"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/piano-fingerprint-tests.XXXXXX")"
trap 'rm -rf -- "$tmp"' EXIT
cc="${CC:-clang}"
cxx="${CXX:-clang++}"
for mode in normal sanitized; do
  flags=(-Wall -Wextra -Werror -g -I "$abi" -I "$src")
  if [[ $mode == sanitized ]]; then
    flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  fi
  for name in piano_gfpia piano_ipc_policy piano_fp_db; do
    "$cc" -std=gnu17 "${flags[@]}" -c "$src/$name.c" -o "$tmp/$name.o"
  done
  "$cxx" -std=c++17 "${flags[@]}" "$here/test_gfpia_protocol.cpp" "$tmp/piano_gfpia.o" -o "$tmp/test_gfpia_protocol"
  "$cxx" -std=c++17 "${flags[@]}" "$here/test_ipc_policy.cpp" "$tmp/piano_ipc_policy.o" "$tmp/piano_fp_db.o" -o "$tmp/test_ipc_policy"
  printf '%s\n' "$mode"
  "$tmp/test_gfpia_protocol"
  "$tmp/test_ipc_policy"
done
