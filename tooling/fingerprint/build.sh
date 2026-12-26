#!/bin/bash
set -euo pipefail
src="$(cd -- "$(dirname -- "$0")" && pwd)"
root="$(cd -- "$src/../.." && pwd)"
out="$root/out/piano-fingerprint"
app="Xiaomi Fingerprint.app"
prefpane="XiaomiFingerprint.prefPane"
stage="$(mktemp -d "${TMPDIR:-/tmp}/piano-fingerprint-build.XXXXXX")"
trap 'rm -rf -- "$stage"' EXIT
export CLANG_MODULE_CACHE_PATH="$stage/clang-cache"

# --sdk avoids the machine's default Command Line Tools SDK selection.
sdk="$(xcrun --sdk macosx --show-sdk-path)"
cc="$(xcrun --sdk macosx --find clang)"
swift="$(xcrun --sdk macosx --find swiftc)"
common=(-target arm64-apple-macos27.0 -isysroot "$sdk" -std=c17 -O2 -Wall -Wextra -Werror
        -I "$root/drivers/PianoFingerprint")
mkdir -p "$stage/$app/Contents/MacOS" "$stage/$app/Contents/Resources" \
         "$stage/$prefpane/Contents/MacOS" "$stage/$prefpane/Contents/Resources"
"$cc" "${common[@]}" -c "$src/piano_ipc.c" -o "$stage/ipc.o"
"$cc" "${common[@]}" -c "$src/piano_ipc_policy.c" -o "$stage/policy.o"
ipc=("$stage/ipc.o" "$stage/policy.o")
"$cc" "${common[@]}" "$src/piano_fp_cli.c" "${ipc[@]}" -o "$stage/piano-fp-cli"
"$cc" "${common[@]}" "$src/piano_fpd.c" "$src/piano_fp_client.c" "$src/piano_gfpia.c" "$src/piano_fp_db.c" "${ipc[@]}" \
  -framework IOKit -framework CoreFoundation -framework SystemConfiguration -o "$stage/piano-fpd"
"$cc" "${common[@]}" "$src/piano_lock_agent.c" "${ipc[@]}" -framework IOKit -framework CoreFoundation -framework CoreGraphics -o "$stage/piano-lock-agent"
"$cc" "${common[@]}" -bundle "$src/pam_piano_fp.c" "${ipc[@]}" -lpam -o "$stage/pam_piano_fp.so"
"$swift" -target arm64-apple-macos27.0 -sdk "$sdk" -swift-version 5 -module-cache-path "$stage/swift-cache" \
  -parse-as-library -O -import-objc-header "$src/piano_ipc.h" "$src/XiaomiFingerprint.swift" "${ipc[@]}" \
  -framework SwiftUI -framework AppKit -framework CoreGraphics \
  -o "$stage/$app/Contents/MacOS/Xiaomi Fingerprint"
"$swift" -target arm64-apple-macos27.0 -sdk "$sdk" -swift-version 5 -module-cache-path "$stage/swift-cache" \
  -parse-as-library -O -DPREFPANE -emit-library -Xlinker -bundle \
  -import-objc-header "$src/piano_ipc.h" "$src/XiaomiFingerprint.swift" "$src/XiaomiFingerprintPrefPane.swift" "${ipc[@]}" \
  -framework SwiftUI -framework AppKit -framework CoreGraphics -framework PreferencePanes \
  -o "$stage/$prefpane/Contents/MacOS/XiaomiFingerprint"
xcrun swift "$src/make_icon.swift" "$stage/$app/Contents/Resources/AppIcon.icns"
cp "$stage/$app/Contents/Resources/AppIcon.icns" "$stage/$prefpane/Contents/Resources/AppIcon.icns"
cp "$src/Info.plist" "$stage/$app/Contents/Info.plist"
cp "$src/PrefPane-Info.plist" "$stage/$prefpane/Contents/Info.plist"
plutil -lint "$src/Info.plist" "$src/PrefPane-Info.plist" "$src/piano-fpd.entitlements" \
  "$src/org.unixnu.piano-fingerprint.plist" "$src/org.unixnu.piano-fingerprint.lock-agent.plist"

binaries=(piano-fp-cli piano-fpd piano-lock-agent pam_piano_fp.so)
for binary in "${binaries[@]}" "$app" "$prefpane"; do
  if [[ "$binary" == "piano-fpd" ]]; then
    codesign --force --sign - --pagesize 4096 --entitlements "$src/piano-fpd.entitlements" "$stage/$binary"
  else
    codesign --force --sign - --pagesize 4096 "$stage/$binary"
  fi
  codesign --verify --strict --verbose=2 "$stage/$binary"
done
codesign --verify --strict --verbose=2 "$stage/$app/Contents/MacOS/Xiaomi Fingerprint"
codesign --verify --strict --verbose=2 "$stage/$prefpane/Contents/MacOS/XiaomiFingerprint"
mkdir -p "$out"
for binary in "${binaries[@]}"; do
  install -m 0755 "$stage/$binary" "$out/$binary"
done
rm -rf "$out/$app" "$out/$prefpane"
ditto "$stage/$app" "$out/$app"
ditto "$stage/$prefpane" "$out/$prefpane"
for plist in "$src"/org.unixnu.piano-fingerprint*.plist; do
  install -m 0644 "$plist" "$out/${plist##*/}"
done
for script in install-tablet.sh uninstall-tablet.sh; do
  install -m 0755 "$src/$script" "$out/$script"
done
for binary in "${binaries[@]}" "$app/Contents/MacOS/Xiaomi Fingerprint" "$prefpane/Contents/MacOS/XiaomiFingerprint"; do
  printf '%s\n' "$out/$binary"
done > "$out/trustcache-executables.txt"
cat "$out/trustcache-executables.txt"
