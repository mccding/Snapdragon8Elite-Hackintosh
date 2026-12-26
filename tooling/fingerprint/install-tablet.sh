#!/bin/bash
set -euo pipefail
umask 077
PATH=/usr/bin:/bin:/usr/sbin:/sbin
here="$(cd -- "$(dirname -- "$0")" && pwd)"
if [[ -f "$here/piano-fpd" ]]; then out="$here"; else out="$here/../../out/piano-fingerprint"; fi
base=/private/var/piano/fingerprint
store="$base/qtee-storage"
daemon=org.unixnu.piano-fingerprint
agent="$daemon.lock-agent"
daemon_plist="/Library/LaunchDaemons/$daemon.plist"
agent_plist="/Library/LaunchAgents/$agent.plist"
app="Xiaomi Fingerprint.app"
prefpane="XiaomiFingerprint.prefPane"
pam_line="auth sufficient $base/bin/pam_piano_fp.so"
die() { printf '%s\n' "$*" >&2; exit 1; }

enable_sudo=0
enable_lock=0
[[ $EUID == 0 && $# -ge 2 && $# -le 4 ]] ||
  die "Usage: sudo $0 LOCAL_USER ASSET_DIRECTORY [--enable-sudo-pam] [--enable-lock-pam]"
local_user="$1"
assets_arg="$2"
shift 2
for flag in "$@"; do
  case "$flag" in
    --enable-sudo-pam) enable_sudo=1 ;;
    --enable-lock-pam) enable_lock=1 ;;
    *) die "Unknown option: $flag" ;;
  esac
done
[[ $local_user =~ ^[a-zA-Z0-9_][a-zA-Z0-9._-]*$ ]] || die "Specify a local account short name."
uid="$(id -u "$local_user")"
[[ $uid =~ ^[0-9]+$ && $uid -ge 500 && $uid -lt 4294967295 ]] || die "A regular local account is required."
uuid="$(dscl . -read "/Users/$local_user" GeneratedUID | awk '$1 == "GeneratedUID:" {print toupper($2)}')"
resolved="$(dsmemberutil getuuid -u "$uid" | tr '[:lower:]' '[:upper:]')"
[[ $uuid =~ ^[A-F0-9-]{36}$ && $uuid == "$resolved" ]] || die "Could not verify the local account UUID."
assets="$(cd -- "$assets_arg" && pwd)"
case "$assets/" in "$base/"*|"$here/"*) die "Provide extracted assets from an external directory.";; esac

# Validate source files before touching the running installation.
binaries=(piano-fp-cli piano-fpd piano-lock-agent pam_piano_fp.so)
payloads=(1000 1001 1113-asp-0 1113-asp-1 1113-asp-2 1113-palm-0 1113-palm-1 1113-palm-2 1005 1014)
sizes=(640 360 512020 512020 512020 512020 512020 512020 116 624)
calibration=(gf_calibration.so gf_fdt_base.so gf_module_info_0.so gf_otp_info.so)
for bin in "${binaries[@]}" "$app" "$prefpane"; do
  codesign --verify --strict "$out/$bin"
done
plutil -lint "$out/$daemon.plist" "$out/$agent.plist" >/dev/null
asset() { [[ -f "$1" && ! -L "$1" && -s "$1" ]] || die "Missing regular asset: $1"; }
asset "$assets/firmware/gfpia.mdt"
for i in "${!payloads[@]}"; do
  path="$assets/init/payload-${payloads[i]}.bin"
  asset "$path"
  [[ "$(stat -f %z "$path")" == "${sizes[i]}" ]] || die "Incorrect payload size: $path"
done
for filename in "${calibration[@]}"; do asset "$assets/data/vendor_de/0/fpdata/$filename"; done
asset "$assets/persist/data/fingerprint_version"
[[ "$(stat -f %z "$assets/persist/data/fingerprint_version")" == 4 ]] || die "Incorrect fingerprint_version size."

safe_dir() {
  local path=$1 metadata owner mode
  [[ ! -L "$path" ]] || die "Unsafe directory: $path"
  if [[ -e "$path" ]]; then
    [[ -d "$path" ]] || die "Expected directory: $path"
    metadata="$(stat -f '%u %Lp' "$path")"
    read -r owner mode <<< "$metadata"
    [[ $owner == 0 && $((8#$mode & 022)) == 0 ]] || die "Unsafe ownership or mode: $path"
  else
    mkdir -m "$2" "$path"
  fi
}
safe_dir /private/var/piano 0755
safe_dir "$base" 0711
chmod 0711 "$base"
safe_dir "$base/bin" 0755
safe_dir "$base/firmware" 0700
safe_dir "$base/init" 0700
safe_dir "$store" 0700
for dir in data data/vendor_de data/vendor_de/0 data/vendor_de/0/fpdata persist persist/data; do
  safe_dir "$store/$dir" 0700
  chmod 0700 "$store/$dir"
done
chmod 0700 "$base/firmware" "$base/init" "$store"
if [[ -e "$base/owner" || -L "$base/owner" ]]; then
  [[ -f "$base/owner" && ! -L "$base/owner" && "$(stat -f '%u %Lp %l' "$base/owner")" == '0 600 1' &&
     "$(cat "$base/owner")" == "$uid $uuid" ]] || die "Existing fingerprint metadata belongs to another account."
elif [[ -e "$base/metadata.v1" || -L "$base/metadata.v1" ]]; then
  die "Existing fingerprint metadata has no owner file."
else
  printf '%s %s\n' "$uid" "$uuid" > "$base/owner"
fi

# Only write calibration seeds on first provisioning. TA files are mutable.
seed() {
  local destination="$store/$1"
  [[ ! -L "$destination" ]] || die "Unsafe storage file: $destination"
  if [[ ! -e "$destination" ]]; then
    install -o root -g wheel -m 0600 "$assets/$1" "$destination"
  else
    [[ -f "$destination" && "$(stat -f '%u %Lp %l' "$destination")" == '0 600 1' ]] ||
      die "Unsafe storage file: $destination"
  fi
}
if launchctl print "system/$daemon" >/dev/null 2>&1; then launchctl bootout "system/$daemon"; fi
if launchctl print "gui/$uid/$agent" >/dev/null 2>&1; then launchctl bootout "gui/$uid/$agent"; fi
if launchctl print "gui/$uid/$daemon.lock-hud" >/dev/null 2>&1; then launchctl bootout "gui/$uid/$daemon.lock-hud"; fi
rm -f -- "/Library/LaunchAgents/$daemon.lock-hud.plist"
for filename in "${calibration[@]}"; do seed "data/vendor_de/0/fpdata/$filename"; done
seed persist/data/fingerprint_version

scratch="$(mktemp -d "$base/.install.XXXXXX")"
appstage=""
pamtmp=""
trap 'rm -rf -- "$scratch"; if [[ -n $appstage ]]; then rm -rf -- "$appstage"; fi; if [[ -n $pamtmp ]]; then rm -f -- "$pamtmp"; fi' EXIT
atomic_install() {
  install -o root -g wheel -m "$1" "$2" "$scratch/file"
  mv -f -- "$scratch/file" "$3"
}
atomic_install 0600 "$assets/firmware/gfpia.mdt" "$base/firmware/gfpia.mdt"
for name in "${payloads[@]}"; do
  atomic_install 0600 "$assets/init/payload-$name.bin" "$base/init/payload-$name.bin"
done
for binary in "${binaries[@]}"; do atomic_install 0755 "$out/$binary" "$base/bin/$binary"; done
for binary in "${binaries[@]}"; do codesign --verify --strict "$base/bin/$binary"; done
install -o root -g wheel -m 0644 "$out/$daemon.plist" "$daemon_plist"
install -o root -g wheel -m 0644 "$out/$agent.plist" "$agent_plist"
appstage="$(mktemp -d "/Applications/.piano-fingerprint.XXXXXX")"
ditto "$out/$app" "$appstage/$app"
codesign --verify --strict "$appstage/$app"
if [[ -e "/Applications/$app" || -L "/Applications/$app" ]]; then
  [[ -d "/Applications/$app" && ! -L "/Applications/$app" &&
    "$(plutil -extract CFBundleIdentifier raw -o - "/Applications/$app/Contents/Info.plist")" == "$daemon.app" ]] ||
      die "An unrelated app occupies /Applications/$app."
  mv -- "/Applications/$app" "$appstage/previous"
fi
if ! mv -- "$appstage/$app" "/Applications/$app"; then
  if [[ -d "$appstage/previous" ]]; then mv -- "$appstage/previous" "/Applications/$app"; fi
  die "Could not publish app bundle."
fi
mkdir -p /Library/PreferencePanes
rm -rf "/Library/PreferencePanes/$prefpane"
ditto "$out/$prefpane" "/Library/PreferencePanes/$prefpane"
chown -R root:wheel "/Library/PreferencePanes/$prefpane"
codesign --verify --strict "/Library/PreferencePanes/$prefpane"

launchctl bootstrap system "$daemon_plist"
if launchctl print "gui/$uid" >/dev/null 2>&1; then
  launchctl bootstrap "gui/$uid" "$agent_plist"
fi

if [[ $enable_sudo == 1 ]]; then
  grep -Eq '^[[:space:]]*auth[[:space:]]+include[[:space:]]+sudo_local([[:space:]]|$)' /etc/pam.d/sudo ||
    die "The installed sudo PAM stack does not include sudo_local."
  grep -Eq '^[[:space:]]*auth[[:space:]]+(required|requisite)[[:space:]]+([^[:space:]]*/)?pam_opendirectory\.so([[:space:]]|$)' /etc/pam.d/sudo ||
    die "Could not identify the password module in sudo."
  pam=/etc/pam.d/sudo_local
  [[ ! -L "$pam" ]] || die "Unsafe sudo_local symlink."
  pamtmp="$(mktemp /etc/pam.d/.piano-sudo.XXXXXX)"
  if [[ -e "$pam" ]]; then
    [[ -f "$pam" && "$(stat -f '%u %l' "$pam")" == '0 1' ]] || die "Unsafe sudo_local file."
    mode="$(stat -f %Lp "$pam")"
    [[ $((8#$mode & 022)) == 0 ]] || die "Unsafe sudo_local permissions."
    awk -v line="$pam_line" '$0 != line { print }' "$pam" > "$pamtmp"
  fi
  printf '%s\n' "$pam_line" >> "$pamtmp"
  chown root:wheel "$pamtmp"
  chmod 0644 "$pamtmp"
  mv -f -- "$pamtmp" "$pam"
  pamtmp=""
fi

if [[ $enable_lock == 1 ]]; then
  for lockpam in /etc/pam.d/screensaver /etc/pam.d/screensaver_new; do
    [[ -f "$lockpam" && ! -L "$lockpam" ]] || continue
    [[ "$(stat -f '%u %l' "$lockpam")" == '0 1' ]] || die "Unsafe PAM file: $lockpam"
    grep -Eq '^[[:space:]]*auth[[:space:]]+(required|requisite)[[:space:]]+([^[:space:]]*/)?pam_opendirectory\.so([[:space:]]|$)' "$lockpam" ||
      die "Could not identify password module in $lockpam."
    pamtmp="$(mktemp /etc/pam.d/.piano-lock.XXXXXX)"
    {
      printf '%s\n' "$pam_line"
      awk -v line="$pam_line" '$0 != line { print }' "$lockpam"
    } > "$pamtmp"
    chown root:wheel "$pamtmp"
    chmod "$(stat -f %Lp "$lockpam")" "$pamtmp"
    mv -f -- "$pamtmp" "$lockpam"
    pamtmp=""
  done
fi
printf 'Installed Xiaomi Fingerprint for UID %s.\n' "$uid"
