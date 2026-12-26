# Xiaomi Fingerprint for piano

The root broker is the sole normal owner of `PianoFingerprintUserClient`.
`piano-fp-cli` and Xiaomi Fingerprint.app use its launchd Unix socket. The
broker checks peer credentials and binds the configured local UID to its
Directory Services UUID. Enrollment requires that account at the console.

The GFPIA engine uses the Phase 2A ABI directly. A reset invalidates the kext's
controller reference, so the engine looks it up again before replaying the
ten captured payloads. Generation changes invalidate in-flight capture.
Sleep cancels the capture and sends screen-off when the broker can acquire
the sensor. Wake replays initialization when a session was open. An idle
session releases the kernel connection after 60 seconds.

The TA manages the encrypted biometric templates in `qtee-storage`.
`metadata.v1` is a root-only, versioned structured file with owner UID,
Goodix IDs, friendly names, and feature preferences. It contains no templates
or hardware authentication tokens. A sensor template absent from that file
has no account association and cannot pass broker authentication.
`delete-all` deletes only the configured account's templates.

## Build and install

From the macOS build host, run these commands.

```sh
bash v070-src/userland/piano-fingerprint/tests/run.sh
bash v070-src/userland/piano-fingerprint/build.sh
```

The build uses an arm64 macOS SDK and emits 4 KiB ad-hoc CodeDirectories.
Add all paths in `v070-src/out/piano-fingerprint/trustcache-executables.txt`
to the tablet's matching trust cache before staging the output directory.
The list contains the app bundle's Mach-O path.

On the tablet, supply a separate directory with these inputs from the same unit.

```text
firmware/gfpia.mdt
init/payload-{1000,1001,1005,1014,1113-asp-{0,1,2},1113-palm-{0,1,2}}.bin
data/vendor_de/0/fpdata/{gf_calibration.so,gf_fdt_base.so,gf_module_info_0.so,gf_otp_info.so}
persist/data/fingerprint_version
```

Run `sudo ./install-tablet.sh LOCAL_USER ASSET_DIRECTORY` from the staged build
output. It provisions the runtime tree, app, LaunchDaemon, and Aqua LaunchAgent.
Existing QTEE seed files are retained. Install with `--enable-sudo-pam` to append
the optional `sudo_local` entry. Enable the sudo toggle in the app after
enrolling. Run `sudo ./uninstall-tablet.sh` to remove the PAM entry and runtime
executables while retaining enrollment metadata and the QTEE store.

Use the CLI from the enrolled owner's account for `enroll`, `verify`, `list`,
`rename`, `delete`, `delete-all`, and `cancel`. Both the owner and root can run
`daemon-ping`, `status`, `init`, and `probe-irq`. With the daemon running, use
`probe-irq` while touching the sensor to check GPIO 85.

## Authentication scope

The sudo adapter requires a fresh match for the owner and a matching random
operation challenge in the HAT returned directly by the trusted GFPIA TA.
Phase 2A exposes GFPIA only, so this flow does not independently validate the
HAT MAC through KeyMint. The adapter returns `PAM_IGNORE` for busy, slow,
missing, disabled, or failed fingerprint authentication so the existing
password module can run. Sudo end-to-end behavior and HAT interoperability
require qualification on the tablet.

The Aqua agent reports lock state and can refresh screen-on state. The UI
persists a lock-screen preference and reports native fingerprint unlock as
unavailable. The furnished sheng implementation requires a native
CryptoTokenKit identity backed by a qualified KeyMint challenge/signing path
for this feature. Phase 2A lacks that backend. Screen lock and password entry
are handled by the native macOS login window.
