#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the trial launcher without macOS, network access, or a real app."""

import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[2] / "tooling/native/piano-cua-trial.sh"
FILENAME = "ChatGPT-darwin-arm64-26.1204.51411.zip"
FIXTURE = b"mock zip contents"
SVC = "Contents/Resources/cua_node/lib/node_modules/@oai/sky/Codex Computer Use.app"
CLI = "Contents/SharedSupport/SkyComputerUseClient.app"
# Directly checked CodeDirectory hashes. Tests must detect a swapped role.
HASHES = {
    "trial": ("2f22af1094abe4fba36953df37f05ef403b0c93e", "5140f486e5260539b876725de1fcd55e87a97bd6",
              "094449ab98b6a735658cfe7fb9b4e0a1e54a8194"),
    "current": ("8d6a64301938402d4fc8f3f850033bff8db12094", "e9f7b8f609c50284a090d67b5fdc7de32b78e24d",
                "6918e2d9d18edc359ee1dd3736ba7a58f10ebefb"),
}


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("perl") and shutil.which("shasum"),
                     "Linux launcher adapter requires Perl and shasum")
class Trial(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.home = self.work / "PRIVATE_MARKER home"
        self.root = self.home / "Library/Application Support/Piano CUA Test"
        self.root.parent.mkdir(parents=True)
        self.current = self.home / "Applications/ChatGPT.app"
        self.trial = self.root / "trial/ChatGPT.app"
        self.deployed = self.root / "current/codex/computer-use/Codex Computer Use.app"
        self.create_app(self.current)
        self.script = self.work / "trial.sh"
        self.command = self.work / "piano-cua.command"
        self.lib = self.work / "Frameworks/HIServices.framework/HIServices"
        self.ax_library()
        raw = SCRIPT.read_text()
        raw = raw.replace("/System/Library/Frameworks/ApplicationServices.framework", str(self.work))
        zip_hash = '9e41b762c79b4bb5463e5bc7b75cce30099394cb444f41be8c1b98a447802f0e'
        self.assertEqual(raw.count(zip_hash), 1)
        raw = raw.replace(zip_hash, hashlib.sha256(FIXTURE).hexdigest())
        raw = raw.replace("PATH=/usr/bin:", f"PATH={self.work}:/usr/bin:")
        raw = raw.replace("app=/Applications/", 'app="$HOME"/absent/')
        raw = raw.replace('[ "$UID" -ne 0 ]', '[ "$SIM_UID" -ne 0 ]')
        for exe in ("codesign", "ditto", "curl", "open"):
            raw = raw.replace("/usr/bin/" + exe, str(self.work / exe))
        raw = raw.replace("/bin/ps ", f"{self.work}/ps ")
        raw = raw.replace("/usr/sbin/spctl ", f"{self.work}/spctl ")
        self.script.write_text(raw)
        self.stub("uname", 'if [ "$1" = -s ]; then echo Darwin; else echo "${ARCH:-arm64}"; fi')
        self.stub("stat", """
[[ "$1" = -f ]]
case "$2" in
    %Lp) /usr/bin/stat -c %a "$3" ;;
    %d:%i) /usr/bin/stat -c %d:%i "$3" ;;
    *) exit 2 ;;
esac""")
        self.stub("sysctl", '''
[ "$1" = -n ]
case "$2" in
    kern.osversion) echo "${BUILD:-26C5035r}" ;;
    kern.osproductversion) echo 27.3 ;;
    kern.piano_cua_compat) [ -n "${SWITCH:-}" ] || exit 1; echo "$SWITCH" ;;
    *) exit 2 ;;
esac''')
        self.stub("ps", '''
[[ "$*" = "-xww -U $UID -o pid=,comm=" ]]
case "${BUSY:-}" in
    empty) exit 0 ;;
    malformed) echo PRIVATE_MARKER; exit 0 ;;
esac
echo '   42000 /PRIVATE_MARKER/ChatGPT Helper'
case "${BUSY:-}" in
    broken) exit 1 ;;
    late) [ ! -f "$HOME/assessed" ] || echo '   42011 Codex' ;;
    early) echo '   42012 SkyComputerUseService' ;;
esac
if [ -e "$HOME/opened" ] || [[ "$ACTION" = status && -n "${LIVE:-}" ]]; then
    echo "   42001 $HOME/ChatGPT.app/Contents/MacOS/ChatGPT"
    if [ "${LIVE:-}" != absent ]; then
        echo '   42002 /PRIVATE_MARKER/Codex Computer Use.app/Contents/MacOS/SkyComputerUseService'
    fi
    case "${LIVE:-}" in
        duplicate) echo '   42004 SkyComputerUseService' ;;
        codex) echo '   42005 /PRIVATE_MARKER/Codex' ;;
        two-hosts) echo '   42006 ChatGPT' ;;
        client|wrong-client|foreign-client) echo '   42003 SkyComputerUseClient' ;;
    esac
fi''')
        self.stub("curl", '''
[[ $1 = -q && "$*" = *"--proto =https --fail"* ]]
[[ "${!#}" = "https://persistent.oaistatic.com/codex-app-prod/$FILENAME" ]]
echo 1 > "$HOME/download"
[ -z "${DOWNLOAD_FAIL:-}" ] || exit 22
while [ "$1" != --output ]; do shift; done
printf 'mock zip contents' > "$2"''')
        self.stub("ditto", '''
if [ "$1" = --qtn ]; then
    cp "$2" "$3"
else
    [[ "$1 $2 $3" = "-x -k --qtn" && -f "$4" ]]
    echo 1 > "$HOME/extract"
    [ -z "${EXTRACT_FAIL:-}" ] || exit 1
    mkdir -p "$5"
    cp -R "$HOME/Applications/ChatGPT.app" "$5/"
fi''')
        self.stub("codesign", r'''
target=${!#}
echo "PRIVATE_MARKER $target" >&2
case "$target" in
    "$0")
        [[ $# = 3 && $1 = --verify ]]
        case "$2" in
            '-R=anchor apple') exit 0 ;;
            '-R=never') [ -z "${BAD_CONTROL:-}" ] || exit 0; exit 3 ;;
        esac
        exit 2 ;;
    *Client.app|42003) id=com.openai.sky.CUAService.cli; role=client ;;
    *'Computer Use.app'|42002) id=com.openai.sky.CUAService; role=service ;;
    *ChatGPT.app|42001) id=com.openai.codex; role=host ;;
    *) exit 2 ;;
esac
case "$target" in
    4200*) live=1 ;;
    *) live=0 ;;
esac
if [ "$1" = --display ]; then
    [[ "$2" = --verbose=4 && $# = 3 ]]
    field=CD_$role
    code=${!field}
    case "$target" in
        "$TRIAL_APP"|"$TRIAL_APP"/*)
            field=TRIAL_$role; code=${!field}
            if [ "${BAD_SOURCE:-}" = "$role" ]; then code=abc; fi ;;
        "$DEPLOYED"|"$DEPLOYED"/*)
            field=CURRENT_$role; code=${!field}
            if [ -f "$DEPLOYED/build" ] && [ "$(cat "$DEPLOYED/build")" = trial ]; then
                field=TRIAL_$role; code=${!field}
            fi
            if [ -f "$HOME/opened" ] && [ "${BAD_DEPLOYED:-}" = "$role" ]; then code=abc; fi
            if [ "${BAD_EXISTING:-}" = "$role" ]; then code=abc; fi ;;
    esac
    if [ "${WRONG:-}" = "$role" ]; then code=abc; fi
    if [ "$live" = 1 ] && [ -n "${UPDATED:-}" ]; then
        case "$role" in host) code=$CURRENT_HOST ;; service) code=$CURRENT_SERVICE ;; esac
    fi
    if [ "$live" = 1 ] && [ "$role" = service ]; then
        case "${LIVE:-}" in
            mixed) code=$CURRENT_SERVICE ;;
            gone) exit 1 ;;
        esac
    fi
    path="$HOME/Library/Application Support/Piano CUA Test/$MODE/run"
    if [ "$MODE" = trial ] && [ "${LIVE:-}" != stray ]; then
        case "$role" in
            host) path="$TRIAL_APP/Contents/MacOS/ChatGPT" ;;
            service) path="$TRIAL_APP/$SERVICE_PATH/Contents/MacOS/SkyComputerUseService" ;;
            client) path="$TRIAL_APP/$SERVICE_PATH/$CLIENT_PATH/Contents/MacOS/SkyComputerUseClient" ;;
        esac
    fi
    if [ "$live" = 1 ] && [ "$role" != host ] && [ -e "$DEPLOYED/build" ]; then
        field=CURRENT_$role
        if [ "$(cat "$DEPLOYED/build")" = trial ] && [ "${LIVE:-}" != ignored ]; then
            field=TRIAL_$role
        fi
        code=${!field}
        if [ "$role" = service ]; then
            if [ "${LIVE:-}" != stale ]; then path="$DEPLOYED/Contents/MacOS/SkyComputerUseService"; fi
            if [ "${LIVE:-}" = daily ]; then
                path="$HOME/.codex/computer-use/Codex Computer Use.app/Contents/MacOS/SkyComputerUseService"
                code=$CURRENT_SERVICE
            fi
            if [ "${LIVE:-}" = embedded ]; then
                path="$HOME/Applications/ChatGPT.app/$SERVICE_PATH/Contents/MacOS/SkyComputerUseService"
                code=$CURRENT_SERVICE
            fi
            if [ "${LIVE:-}" = confusing ]; then path="/opt/Executable=$path"; fi
            if [ "${LIVE:-}" = off-by-one ]; then path="$path.old"; fi
            if [ "${LIVE:-}" = swapped ]; then
                path="$DEPLOYED/$CLIENT_PATH/Contents/MacOS/SkyComputerUseClient"
            fi
        else
            if [ "${LIVE:-}" != foreign-client ]; then
                path="$DEPLOYED/$CLIENT_PATH/Contents/MacOS/SkyComputerUseClient"
            fi
            if [ "${LIVE:-}" = wrong-client ]; then code=$CURRENT_CLIENT; fi
        fi
    fi
    if [ "$live" = 1 ] && [ "$role" = host ]; then
        if [ "$code" = "$CURRENT_HOST" ] && [ "${LIVE:-}" != foreign-host ]; then
            path="$HOME/Applications/ChatGPT.app/Contents/MacOS/ChatGPT"
        fi
        if [ "${LIVE:-}" = wrong-host ]; then code=$TRIAL_host; fi
    fi
    echo "Executable=$path" >&2
    echo "CDHash=$code" >&2
    exit 0
fi
[ "$1" = --verify ]; shift
if [ "$live" = 0 ]; then
    if [ "$role" = host ] || { [ "$role" = service ] && [ "$target" = "$DEPLOYED" ]; }; then
        [ "$1" = --deep ]; shift
    fi
    if [ "$target" = "$DEPLOYED" ] && [ -f "$HOME/source-assessed" ] &&
        [ -n "${CHANGED_BEFORE_OPEN:-}" ]; then exit 3; fi
    [ "$1" = --strict ]; shift
fi
req='-R=anchor apple generic and certificate leaf[subject.OU] = "2DC432GLL2" and identifier "'$id'"'
[[ $# = 2 && "$1" = "$req" ]] || exit 2
[ "${BAD_SIGNATURE:-}" != "$role" ] || exit 3''')
        self.stub("spctl", '''
[[ "$1 $2 $3" = "--assess --type execute" && ( "$4" = "$EXPECTED" || "$4" = "$TRIAL_APP" ) ]]
if [ "$4" = "$TRIAL_APP" ]; then
    [ -z "${TRIAL_GATE_FAIL:-}" ] || exit 1
    touch "$HOME/source-assessed"
fi
touch "$HOME/assessed"
[ -z "${GATE_FAIL:-}" ]''')
        self.stub("open", '''
p="$HOME/Library/Application Support/Piano CUA Test/$MODE"
[[ "$1 $2" = "-n --env" && "$3" = "CODEX_HOME=$p/codex" ]]
[[ $4 = --env && "$5" = "CODEX_ELECTRON_USER_DATA_PATH=$p/electron" ]]
shift 5
[[ -z "${CODEX_ELECTRON_COMPUTER_USE_APP_PATH:-}${SKY_CUA_SERVICE_PATH:-}" ]]
[[ -z "${CODEX_ELECTRON_SKIP_COMPUTER_USE_CANONICAL_REFRESH:-}${SKY_CUA_SERVICE_NATIVE_PIPE_PATH:-}" ]]
[[ -z "${CODEX_ELECTRON_RESOURCES_PATH:-}${SKY_CUA_NATIVE_PIPE:-}${SKY_CUA_NATIVE_PIPE_DIRECTORY:-}" ]]
# Simulate the pinned host. An override refreshes both executables on
# every new host process unless it reuses an existing deployment.
if [ "$ACTION" = compat ] || [ "$ACTION" = current ]; then
    build=current
    reuse=0
    if [ "$ACTION" = compat ]; then
        [[ "$MODE" = current && "$1" = --env && -f "$HOME/source-assessed" ]]
        [[ "$2" = "CODEX_ELECTRON_COMPUTER_USE_APP_PATH=$TRIAL_APP/$SERVICE_PATH" ]]
        shift 2
        build=trial
        if [ "$1" = --env ]; then
            [[ "$2" = CODEX_ELECTRON_SKIP_COMPUTER_USE_CANONICAL_REFRESH=1 ]]
            [[ -f "$DEPLOYED/build" && "$(cat "$DEPLOYED/build")" = trial ]]
            shift 2
            reuse=1
        fi
    fi
    if [ "$reuse" = 0 ]; then
        mkdir -p "$DEPLOYED/Contents/MacOS" "$DEPLOYED/$CLIENT_PATH/Contents/MacOS"
        for exe in "$DEPLOYED/Contents/MacOS/SkyComputerUseService" \\
            "$DEPLOYED/$CLIENT_PATH/Contents/MacOS/SkyComputerUseClient"; do
            echo "$build" > "$exe.new"
            mv "$exe.new" "$exe"
        done
        echo "$build" > "$DEPLOYED/build"
        echo "$build" >> "$HOME/copies"
    fi
fi
[[ $# = 3 && $1 = "$EXPECTED" && $2 = --args && "$3" = "--user-data-dir=$p/electron" ]]
[[ -d "$p/codex" && -d "$p/electron" && -e "$HOME/assessed" ]]
[[ -z "${CODEX_HOME:-}${CODEX_ELECTRON_USER_DATA_PATH:-}${SYSTEM_VERSION_COMPAT:-}" ]]
[ -z "${LAUNCH_FAIL:-}" ] || exit 1
touch "$HOME/opened"''')

    @staticmethod
    def create_app(app):
        for path, exe in ((app, "ChatGPT"), (app / SVC, "SkyComputerUseService"),
                          (app / SVC / CLI, "SkyComputerUseClient")):
            folder = path / "Contents/MacOS"
            folder.mkdir(parents=True)
            (folder / exe).touch()

    def stub(self, name, body):
        path = self.work / name
        path.write_text("#!/bin/bash\nset -eu\n" + body + "\n")
        path.chmod(0o700)

    def launch(self, arg="--trial", fail=None, **variables):
        quick = arg in ("--launch", None)
        mode = "current" if quick or arg in ("--current", "--compat", "--prepare") else "trial"
        app = self.current if mode == "current" else self.root / mode / "ChatGPT.app"
        env = dict(os.environ, HOME=str(self.home), SIM_UID="1000", MODE=mode, EXPECTED=str(app),
                   CURRENT_HOST=HASHES["current"][0], CURRENT_SERVICE=HASHES["current"][1],
                   FILENAME=FILENAME, CODEX_HOME="PRIVATE_MARKER",
                   CODEX_ELECTRON_USER_DATA_PATH="PRIVATE_MARKER", SYSTEM_VERSION_COMPAT="1")
        env.update(dict(zip(("CD_host", "CD_service", "CD_client"), HASHES[mode])))
        env.update(dict(zip(("CURRENT_host", "CURRENT_service", "CURRENT_client"), HASHES["current"])))
        env.update(dict(zip(("TRIAL_host", "TRIAL_service", "TRIAL_client"), HASHES["trial"])))
        env.update(TRIAL_APP=str(self.trial), DEPLOYED=str(self.deployed), SERVICE_PATH=SVC, CLIENT_PATH=CLI,
                   ACTION="compat" if quick else arg[2:], CURRENT_CLIENT=HASHES["current"][2],
                   CODEX_ELECTRON_SKIP_COMPUTER_USE_CANONICAL_REFRESH="1",
                   CODEX_ELECTRON_COMPUTER_USE_APP_PATH="PRIVATE_MARKER",
                   CODEX_ELECTRON_RESOURCES_PATH="PRIVATE_MARKER",
                   SKY_CUA_NATIVE_PIPE="1", SKY_CUA_NATIVE_PIPE_DIRECTORY="PRIVATE_MARKER",
                   SKY_CUA_SERVICE_PATH="PRIVATE_MARKER", SKY_CUA_SERVICE_NATIVE_PIPE_PATH="PRIVATE_MARKER")
        env.update(variables)
        if arg is None:
            shutil.copyfile(self.script, self.command)
            cmd = ["bash", self.command]
        else:
            cmd = ["bash", self.script, arg]
        p = subprocess.run(cmd, env=env, input="\n", text=True, timeout=15, capture_output=True)
        out = p.stdout + p.stderr
        self.assertEqual(p.returncode, 1 if fail else 0, out)
        if fail:
            self.assertIn("stopped=" + fail + "\n", out)
            self.assertFalse((self.home / "opened").exists())
        for private in ("PRIVATE_MARKER", "42001", "42002", str(self.home), "2DC432GLL2"):
            self.assertNotIn(private, out)
        return out

    def seed_trial(self):
        self.root.mkdir(mode=0o700, exist_ok=True)
        self.trial.parent.mkdir(mode=0o700, exist_ok=True)
        self.create_app(self.trial)

    def ax_library(self, *extra, controls=True):
        self.lib.parent.mkdir(parents=True, exist_ok=True)
        names = ["AXIsProcessTrusted", "AXIsProcessTrustedWithOptions", "kAXTrustedCheckOptionPrompt"]
        names = (names if controls else []) + list(extra)
        source = "".join(f"int {name};\n" for name in names)
        cc = shlex.split(os.environ.get("CC") or "cc")
        subprocess.run([*cc, "-x", "c", "-shared", "-fPIC", "-o", self.lib, "-"],
                       input=source, text=True, check=True)

    def test_launch_uses_the_same_read_only_ax_lookup_as_diagnostic(self):
        def lookup(script):
            return script.split("symbols=$(perl -T -MDynaLoader", 1)[1].split("|| symbols=unknown", 1)[0]
        self.assertEqual(lookup(SCRIPT.read_text()), lookup(SCRIPT.with_name("piano-cua-check.sh").read_text()))

    def test_rejects_incomplete_process_inventory_before_launch(self):
        for state in ("empty", "malformed"):
            self.launch("--current", fail="process-list", BUSY=state)
        self.assertFalse(self.root.exists())

    def test_only_one_host_and_exact_live_role_paths_can_confirm_a_pair(self):
        self.seed_trial()
        for live in ("codex", "two-hosts", "swapped"):
            with self.subTest(live=live):
                report = self.launch("--compat", LIVE=live)
                (self.home / "opened").unlink()
                self.assertIn("pair=inconclusive", report)
                self.assertNotIn("pair=compat", report)
        self.deployed.joinpath("build").unlink()
        self.assertIn("pair=inconclusive", self.launch("--status", LIVE="stray"))

    def test_launch_requires_exact_gap(self):
        self.lib.unlink()
        self.launch("--launch", fail="ax-probe-inconclusive")
        self.launch("--compat", fail="ax-probe-inconclusive")
        self.ax_library("AXIsProcessTrusted", controls=False)
        self.launch(None, fail="ax-probe-inconclusive")
        self.ax_library("piano_nonexistent_ax_control")
        self.launch("--launch", fail="ax-probe-inconclusive")
        bundle, all_apps = "kAXTrustedCheckOptionTargetBundleIdentifier", "kAXTrustedCheckTargetAllApplications"
        for symbols in ((bundle,), (all_apps,), (bundle, all_apps)):
            self.ax_library(*symbols)
            self.launch(None, fail="ax-environment-changed")
            self.launch("--compat", fail="ax-environment-changed")
        self.assertFalse(self.root.exists())

    def test_launch_never_installs_or_downloads(self):
        self.launch(None, fail="setup-required")
        self.assertFalse(self.root.exists())
        self.launch("--prepare")
        self.launch("--launch", fail="setup-required")
        self.launch("--current")
        (self.home / "opened").unlink()
        self.trial.parent.mkdir(mode=0o700)
        (self.home / "Downloads").mkdir()
        (self.home / "Downloads" / FILENAME).write_bytes(FIXTURE)
        self.launch(None, fail="trial-required")
        self.assertFalse(self.trial.exists())
        for name in ("download", "extract"):
            self.assertFalse((self.home / name).exists())

    def test_device_sequence_and_quick_relaunch(self):
        # Both observed device pairs had an absent short-lived client.
        self.seed_trial()
        self.launch("--prepare")
        cfg = self.root / "current/codex/config.toml"
        cfg.write_text("PRIVATE_MARKER")
        for mode, pair, service in [("--compat", "compat", "trial"), ("--current", "current", "current")]:
            out = self.launch(mode)
            expected = ("live.host=current source=installed\n"
                        f"live.service={service} source=deployed\n"
                        "live.client=not-observed source=unknown\n"
                        f"pair={pair}\n")
            self.assertIn(expected, out)
            (self.home / "opened").unlink()
        # Switching back must refresh, subsequent shortcuts should reuse the same files.
        for entry in (None, "--launch", None):
            out = self.launch(entry)
            self.assertIn("piano-cua-trial 5", out)
            self.assertIn("ax.environment=matches-beta1-gap", out)
            self.assertIn("host=26.1218.102019 helper=26.1204.1002225", out)
            self.assertIn("launch=requested", out)
            self.assertNotIn("pair=", out)
            self.assertNotIn("按回车", out)
            self.assertEqual((self.deployed / "build").read_text(), "trial\n")
            self.assertIn("pair=compat", self.launch("--status", CD_host=HASHES["current"][0]))
            (self.home / "opened").unlink()
        self.assertIn("pair=current", self.launch("--current"))
        self.assertEqual(cfg.read_text(), "PRIVATE_MARKER")
        for name in (".codex", "download", "extract"):
            self.assertFalse((self.home / name).exists())

    def test_relaunch_keeps_both_verified_files_and_the_existing_receipt(self):
        self.seed_trial()
        self.launch("--prepare")
        receipt = self.root / "current/electron/computer-use-helper.receipt"
        receipt.write_text("PRIVATE_MARKER")
        self.launch("--compat")
        service = self.deployed / "Contents/MacOS/SkyComputerUseService"
        client = self.deployed / CLI / "Contents/MacOS/SkyComputerUseClient"
        original = tuple(f.stat().st_ino for f in [service, client, receipt])
        for entry in ("--launch", None, "--launch"):
            (self.home / "opened").unlink()
            out = self.launch(entry)
            self.assertEqual((self.home / "copies").read_text(), "trial\n")
            self.assertEqual(original, tuple(f.stat().st_ino for f in [service, client, receipt]))
            self.assertIn("deployment=reuse", out)
            self.assertEqual(receipt.read_text(), "PRIVATE_MARKER")
        (self.home / "opened").unlink()
        self.assertIn("deployment=refresh", self.launch("--compat"))
        (self.home / "opened").unlink()
        self.assertIn("deployment=bundled", self.launch("--current"))
        (self.home / "opened").unlink()
        self.assertIn("deployment=refresh", self.launch(None))
        self.assertEqual((self.home / "copies").read_text().split(), ["trial", "trial", "current", "trial"])

    def test_shortcut_checks_deployment_again_after_verifying_the_source(self):
        self.seed_trial()
        self.launch("--compat")
        (self.home / "opened").unlink()
        (self.home / "source-assessed").unlink()
        self.launch("--launch", fail="deployment-changed", CHANGED_BEFORE_OPEN="1")
        self.assertEqual((self.home / "copies").read_text(), "trial\n")

    def test_unconfirmed_live_service_still_reports_the_verified_disk_pair(self):
        self.seed_trial()
        self.launch("--compat")
        for state, live, reason in [
                ("absent", "not-observed source=unknown", "service-not-observed"),
                ("gone", "unverified source=unknown", "service-unverified"),
                ("duplicate", "multiple source=unknown", "service-multiple"),
                ("stale", "trial source=trial", "service-source"),
                ("off-by-one", "trial source=external", "service-source"),
                ("embedded", "current source=embedded", "service-source"),
                ("daily", "current source=default", "service-source"),
                ("ignored", "current source=deployed", "deployment-mismatch"),
                ("wrong-client", "trial source=deployed", "client-mismatch")]:
            with self.subTest(state=state):
                out = self.launch("--status", CD_host=HASHES["current"][0], LIVE=state)
                self.assertIn(f"live.service={live}\n", out)
                self.assertIn("disk.service=trial disk.client=trial", out)
                self.assertIn("pair=inconclusive", out)
                self.assertIn("pair.reason=" + reason + "\n", out)
        out = self.launch("--status", CD_host=HASHES["current"][0], BAD_DEPLOYED="client")
        self.assertIn("disk.service=trial disk.client=other", out)
        self.assertIn("pair=inconclusive", out)
        self.assertIn("pair.reason=deployment-mismatch", out)

    def test_old_host_cannot_claim_a_helper_in_the_current_profile(self):
        # A working --compat deployment has the same helper CDHashes as
        # --trial. The process paths must disambiguate the two profiles.
        self.seed_trial()
        self.assertIn("pair=compat", self.launch("--compat"))
        for live in ("yes", "client"):
            out = self.launch("--status", LIVE=live)
            self.assertIn("live.host=trial source=trial", out)
            self.assertIn("live.service=trial source=deployed", out)
            self.assertIn("pair=inconclusive", out)
            self.assertNotIn("pair=trial", out)
            out = self.launch("--status", LIVE=live, CD_host=HASHES["current"][0])
            self.assertIn("pair=compat", out)

    def test_launch_stops_on_changed_source_or_destination(self):
        self.seed_trial()
        self.launch("--current")
        (self.home / "opened").unlink()
        for name, value, reason in (
                ("WRONG", "host", "host-build-mismatch"), ("BAD_SOURCE", "client", "client-build-mismatch"),
                ("BAD_SOURCE", "service", "service-build-mismatch"), ("TRIAL_GATE_FAIL", "1", "gatekeeper"),
                ("BAD_SIGNATURE", "host", "host-signature"), ("BAD_EXISTING", "client", "unknown-destination"),
                ("BAD_CONTROL", "1", "signature-control"), ("SWITCH", "1", "kernel-compat-active"),
                ("BUILD", "26C62", "unexpected-system"), ("BUSY", "early", "still-running"),
                ("BUSY", "late", "still-running"), ("LAUNCH_FAIL", "1", "launch")):
            with self.subTest(name=name, value=value):
                self.launch(None, fail=reason, **{name: value})
        self.assertFalse((self.home / "download").exists())

    def test_prepare(self):
        self.assertIn("profile=ready", self.launch("--prepare"))
        self.assertIn("current/codex", self.launch("--prepare"))
        self.assertIn("profile.config=missing-or-empty", self.launch("--prepare"))
        for part in ("codex", "electron"):
            self.assertEqual((self.root / "current" / part).stat().st_mode & 0o777, 0o700)
        for name in ("opened", "assessed", "source-assessed", "download", ".codex"):
            self.assertFalse((self.home / name).exists())
        self.assertFalse((self.root / "trial").exists())

    def test_compat_and_restore(self):
        self.seed_trial()
        self.launch("--prepare")
        for folder in (self.home / ".codex", self.root / "trial/codex", self.root / "current/codex"):
            folder.mkdir(exist_ok=True, mode=0o700)
            (folder / "config.toml").write_text("PRIVATE_MARKER " + folder.parent.name)
        self.assertIn("profile.config=present", self.launch("--prepare"))
        expected = {p: p.read_bytes() for p in self.home.rglob("config.toml")}
        for mode, pair in [("--current", "current"), ("--compat", "compat"),
                           ("--compat", "compat"), ("--current", "current")]:
            with self.subTest(mode=mode):
                out = self.launch(mode, LIVE="client")
                self.assertIn("pair=" + pair + "\n", out)
                self.assertIn("host=26.1218.102019", out)
                if mode == "--compat":
                    self.assertIn("helper=26.1204.1002225", out)
                    self.assertIn("live.service=trial source=deployed", out)
                    self.assertIn("live.client=trial", out)
                    self.assertIn("pair=compat", self.launch("--status", LIVE="client",
                                                          CD_host=HASHES["current"][0]))
                self.assertFalse((self.home / "download").exists())
                self.assertEqual({p: p.read_bytes() for p in self.home.rglob("config.toml")}, expected)
                (self.home / "opened").unlink()
        self.assertEqual((self.deployed / "build").read_text(), "current\n")

    def test_compat_no_cli_and_mismatch(self):
        self.seed_trial()
        self.assertIn("pair=compat", self.launch("--compat"))
        for field, value in (("LIVE", "ignored"), ("LIVE", "stale"), ("LIVE", "duplicate"),
                             ("LIVE", "wrong-client"), ("LIVE", "wrong-host"), ("LIVE", "gone"),
                             ("BAD_DEPLOYED", "client")):
            with self.subTest(field=field, value=value):
                (self.home / "opened").unlink()
                output = self.launch("--compat", **{field: value})
                self.assertIn("pair=inconclusive", output)
                self.assertNotIn("pair=compat\n", output)

    def test_compat_preflight(self):
        self.launch("--compat", fail="trial-required")
        self.seed_trial()
        for role in ("host", "service", "client"):
            self.launch("--compat", fail=role + "-build-mismatch", BAD_SOURCE=role)
            self.launch("--compat", fail=role + "-build-mismatch", WRONG=role)
        self.launch("--compat", fail="gatekeeper", TRIAL_GATE_FAIL="1")
        self.launch("--compat", fail="kernel-compat-active", SWITCH="1")
        self.launch("--compat", fail="still-running", BUSY="late")
        self.launch("--compat", fail="launch", LAUNCH_FAIL="1")
        self.assertFalse((self.home / "download").exists())

    def test_compat_rejects_redirected_deployment(self):
        self.seed_trial()
        self.launch("--prepare")
        self.deployed.parent.symlink_to(self.home)
        self.launch("--compat", fail="unsafe-destination")
        self.deployed.parent.unlink()
        self.deployed.parent.mkdir()
        self.deployed.symlink_to(self.trial / SVC)
        self.launch("--compat", fail="unsafe-destination")
        self.deployed.unlink()
        self.deployed.mkdir()
        self.launch("--compat", fail="unknown-destination", BAD_EXISTING="service")
        receipt = self.root / "current/electron/computer-use-helper.receipt"
        receipt.symlink_to(self.home / "missing")
        self.launch("--compat", fail="unsafe-destination")

    def test_compat_reuses_local_zip_without_opening_old_host(self):
        archive = self.home / "Downloads" / FILENAME
        archive.parent.mkdir()
        archive.write_bytes(b"partial")
        self.launch("--compat", fail="archive-mismatch")
        self.assertFalse((self.home / "extract").exists())
        archive.write_bytes(FIXTURE)
        out = self.launch("--compat")
        self.assertIn("archive.sha256=match", out)
        self.assertIn("pair=compat", out)
        self.assertTrue(self.trial.is_dir())
        self.assertFalse((self.root / "trial/codex").exists())
        self.assertFalse((self.home / "download").exists())
        self.assertEqual(archive.read_bytes(), FIXTURE)

    def test_both_modes_require_matching_path_and_deployment(self):
        self.seed_trial()
        for mode in ("--current", "--compat"):
            for key, value in (("LIVE", "stale"), ("LIVE", "off-by-one"),
                               ("LIVE", "foreign-client"), ("LIVE", "foreign-host"),
                               ("LIVE", "confusing"), ("BAD_DEPLOYED", "client"),
                               ("BAD_DEPLOYED", "service")):
                with self.subTest(mode=mode, key=key, value=value):
                    self.assertIn("pair=inconclusive", self.launch(mode, **{key: value}))
                    (self.home / "opened").unlink()
        self.launch("--current")
        self.assertIn("pair=current", self.launch("--status", CD_host=HASHES["current"][0]))
        self.assertIn("pair=inconclusive", self.launch("--status", CD_host=HASHES["current"][0], LIVE="stale"))

    def test_existing_deployment_rejects_unknown_client(self):
        self.seed_trial()
        self.launch("--current")
        (self.home / "opened").unlink()
        self.launch("--compat", fail="unknown-destination", BAD_EXISTING="client")
        binary = self.deployed / CLI / "Contents/MacOS/SkyComputerUseClient"
        binary.unlink()
        binary.symlink_to(self.trial / SVC / CLI / "Contents/MacOS/SkyComputerUseClient")
        self.launch("--current", fail="unknown-destination")
        self.assertEqual((self.deployed / "build").read_text(), "current\n")

    def test_arguments(self):
        subprocess.run(["bash", "-n", SCRIPT], check=True)
        for args, rc in (([], 2), (["--help"], 0), (["--trial", "--current"], 2), (["--force"], 2)):
            self.assertEqual(subprocess.run(["bash", SCRIPT, *args], capture_output=True).returncode, rc)

    def test_download_and_reuse(self):
        txt = self.launch()
        self.assertIn("archive.sha256=match", txt)
        self.assertIn("pair=trial", txt)
        self.assertIn("live.service=trial source=trial", txt)
        self.assertIn("live.client=not-observed", txt)
        self.assertTrue((self.home / "download").exists())
        self.assertTrue((self.home / "opened").exists())
        self.assertFalse(any(self.root.rglob("*.zip")))
        (self.home / "opened").unlink()
        self.assertIn("pair=trial", self.launch(DOWNLOAD_FAIL="1"))
        self.assertFalse((self.home / ".codex").exists())

    def test_wrong_release_after_launch(self):
        txt = self.launch(UPDATED="1")
        self.assertIn("live.host=current", txt)
        self.assertIn("live.service=current", txt)
        self.assertIn("pair=inconclusive", txt)

    def test_existing_zip(self):
        path = self.home / "Downloads" / FILENAME
        path.parent.mkdir()
        path.write_bytes(b"partial")
        self.launch(fail="archive-mismatch")
        self.assertFalse((self.home / "extract").exists())
        self.assertFalse((self.home / "download").exists())
        path.write_bytes(FIXTURE)
        self.assertIn("pair=trial", self.launch())
        self.assertEqual(path.read_bytes(), FIXTURE)
        self.assertFalse((self.home / "download").exists())

    def test_installed_reference(self):
        self.assertIn("pair=current", self.launch("--current"))
        self.assertFalse((self.home / "download").exists())
        self.assertFalse((self.root / "trial").exists())

    def test_status_read_only_and_mixed_versions(self):
        for live, result in (("duplicate", "service=multiple"), ("gone", "service=unverified"),
                             ("mixed", "service=current"), ("", "host=not-observed")):
            txt = self.launch("--status", LIVE=live)
            self.assertIn(result, txt)
            self.assertIn("pair=inconclusive", txt)
        self.assertIn("pair=trial", self.launch("--status", LIVE="client"))
        self.assertFalse(self.root.exists())
        self.assertFalse((self.home / "opened").exists())

    def test_preflight(self):
        for var, value, message in (
                ("ARCH", "x86_64", "macos-arm64-required"), ("SIM_UID", "0", "run-as-normal-user"),
                ("BUILD", "26C62", "unexpected-system"), ("SWITCH", "1", "kernel-compat-active"),
                ("BAD_CONTROL", "1", "signature-control"), ("BUSY", "early", "still-running"),
                ("BUSY", "broken", "process-list")):
            with self.subTest(var=var, value=value):
                self.launch(fail=message, **{var: value})
        self.assertFalse(self.root.exists())
        self.assertFalse((self.home / "download").exists())

    def test_verification_fails_closed(self):
        for variable, value, error in (
                ("DOWNLOAD_FAIL", "1", "download"), ("EXTRACT_FAIL", "1", "extract"),
                ("BAD_SIGNATURE", "host", "host-signature"), ("BAD_SIGNATURE", "service", "service-signature"),
                ("BAD_SIGNATURE", "client", "client-signature"), ("WRONG", "host", "host-build-mismatch"),
                ("WRONG", "service", "service-build-mismatch"), ("WRONG", "client", "client-build-mismatch"),
                ("GATE_FAIL", "1", "gatekeeper"), ("BUSY", "late", "still-running"),
                ("LAUNCH_FAIL", "1", "launch")):
            with self.subTest(var=variable, value=value):
                self.launch(fail=error, **{variable: value})

    def test_reject_untrusted_locations(self):
        self.root.symlink_to(self.home / "Applications")
        self.launch(fail="unsafe-directory")
        self.root.unlink()
        self.root.mkdir(mode=0o700)
        self.root.chmod(0o755)
        self.launch(fail="unsafe-directory")
        self.root.chmod(0o700)
        (self.root / "trial").mkdir(mode=0o700)
        (self.root / "trial/ChatGPT.app").symlink_to(self.current)
        self.launch(fail="host-bundle")
        self.assertFalse((self.home / "download").exists())


if __name__ == "__main__":
    unittest.main()
