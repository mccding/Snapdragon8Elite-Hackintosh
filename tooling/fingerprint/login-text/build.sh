#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build piano-login-text-mount (arm64e, 4K-signed with com.apple.private.bindfs-allow)
# and generate the tablet's patched loginwindow.loctable overlay files without modifying
# the sealed macOS system snapshot.
set -euo pipefail

src="$(cd -- "$(dirname -- "$0")" && pwd)"
root="$(cd -- "$src/../../.." && pwd)"
out="$root/out/piano-login-text"
mkdir -p "$out"

sdk="$(xcrun --sdk macosx --show-sdk-path)"
cc="$(xcrun --sdk macosx --find clang)"
"$cc" -arch arm64e -isysroot "$sdk" -O2 -Wall -Wextra -Werror \
  "$src/piano-login-text-mount.c" -o "$out/piano-login-text-mount"
codesign --force --sign - --pagesize 4096 \
  --entitlements "$src/mount-entitlements.plist" \
  "$out/piano-login-text-mount"
codesign --verify --strict --verbose=2 "$out/piano-login-text-mount"
install -m 0644 "$src/com.piano.login-text.plist" "$out/com.piano.login-text.plist"
printf '%s\n' "$out/piano-login-text-mount" > "$out/trustcache-executables.txt"
cat "$out/trustcache-executables.txt"
