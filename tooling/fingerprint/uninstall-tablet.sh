#!/bin/bash
set -euo pipefail
umask 077
PATH=/usr/bin:/bin:/usr/sbin:/sbin
[[ $EUID == 0 && $# == 0 ]] || { echo "Usage: sudo $0" >&2; exit 1; }
base=/private/var/piano/fingerprint
daemon=org.unixnu.piano-fingerprint
agent="$daemon.lock-agent"
hud="$daemon.lock-hud"
line="auth sufficient $base/bin/pam_piano_fp.so"
for pam in /etc/pam.d/sudo_local /etc/pam.d/screensaver /etc/pam.d/screensaver_new; do
  if [[ -e "$pam" || -L "$pam" ]]; then
    [[ -f "$pam" && ! -L "$pam" && "$(stat -f '%u %l' "$pam")" == '0 1' ]] ||
      { echo "Cannot safely remove the fingerprint entry from $pam." >&2; exit 1; }
    if grep -Fxq "$line" "$pam"; then
      scratch="$(mktemp /etc/pam.d/.piano-pam.XXXXXX)"
      awk -v line="$line" '$0 != line { print }' "$pam" > "$scratch"
      chown root:wheel "$scratch"
      chmod "$(stat -f %Lp "$pam")" "$scratch"
      mv -f -- "$scratch" "$pam"
    fi
  fi
done
if [[ -f "$base/owner" && ! -L "$base/owner" ]]; then
  read -r uid _ < "$base/owner"
  if [[ "$uid" =~ ^[0-9]+$ ]] && launchctl print "gui/$uid/$agent" >/dev/null 2>&1; then
    launchctl bootout "gui/$uid/$agent"
  fi
  if [[ "$uid" =~ ^[0-9]+$ ]] && launchctl print "gui/$uid/$hud" >/dev/null 2>&1; then
    launchctl bootout "gui/$uid/$hud"
  fi
fi
if launchctl print "system/$daemon" >/dev/null 2>&1; then launchctl bootout "system/$daemon"; fi
rm -f -- "/Library/LaunchDaemons/$daemon.plist" "/Library/LaunchAgents/$agent.plist" "/Library/LaunchAgents/$hud.plist"
for binary in piano-fp-cli piano-fpd piano-lock-agent pam_piano_fp.so; do
  rm -f -- "$base/bin/$binary"
done
app="/Applications/Xiaomi Fingerprint.app"
if [[ -d "$app" && ! -L "$app" ]] &&
   [[ "$(plutil -extract CFBundleIdentifier raw -o - "$app/Contents/Info.plist")" == "$daemon.app" ]]; then
  rm -rf -- "$app"
fi
prefpane="/Library/PreferencePanes/XiaomiFingerprint.prefPane"
if [[ -d "$prefpane" && ! -L "$prefpane" ]] &&
   [[ "$(plutil -extract CFBundleIdentifier raw -o - "$prefpane/Contents/Info.plist")" == "$daemon.prefpane" ]]; then
  rm -rf -- "$prefpane"
fi
printf 'Removed the fingerprint app and services. Enrollment metadata and QTEE storage are available for reinstall.\n'
