# Custom Boot Login & Lock Screen Captions (`piano-login-text`)

Opt-in `bindfs` union overlay for customizing macOS loginwindow captions on Xiaomi Pad 8 Pro (`piano`) without touching the sealed APFS system volume:

- **First boot login screen** (`SecurityAgentPlugins/loginwindow.bundle/.../loginwindow.loctable`, key `AHP_REQ_LOGIN`): informs the user that a password is required on initial boot before fingerprint unlock is armed (e.g. `系统首次开机请输入密码解锁`).
- **Post-login lock screen** (`loginwindow.app/.../loginwindow.loctable`, keys `Enter your password to unlock the screen.` and `TOUCH_ID_OR_PASSWORD`): prompts for password or Touch ID / fingerprint unlock (`请输入密码或按指纹解锁`) to match `piano-fpd` + Lock Screen HUD.

## Build & Install

1. Build and 4K ad-hoc sign with `com.apple.private.bindfs-allow`:
   ```bash
   bash tooling/fingerprint/login-text/build.sh
   ```
2. Add the CDHash of `out/piano-login-text/piano-login-text-mount` to the tablet's loadable trustcache (`kernel.macho.trustcache`).
3. Copy the stock `loginwindow.loctable` files from the tablet into `/private/var/piano/login-text/{plugin,app}/loginwindow.loctable`, patch the desired localized keys with `plutil`, install `/usr/local/libexec/piano-login-text-mount` (`0755`) and `/Library/LaunchDaemons/com.piano.login-text.plist` (`0644`), and reboot.
4. Disable at any time via kill switch: `touch /private/var/db/piano-userland/login-text/off`.
