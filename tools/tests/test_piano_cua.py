#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the read-only probe with synthetic HIServices and system tool responses."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PROBE = REPO / "tooling/native/piano-cua-check.sh"
CC = shlex.split(os.environ.get("CC") or "cc")


class ComputerUse(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)

    def test_usage(self):
        subprocess.run(["bash", "-n", PROBE], check=True)
        for args, code in [(["--help"], 0), (["--app"], 2), (["--write"], 2)]:
            with self.subTest(args=args):
                p = subprocess.run(["bash", PROBE, *args], capture_output=True)
                self.assertEqual(p.returncode, code)

    def shim(self, name, code):
        path = self.work / name
        path.write_text("#!/bin/bash\nset -eu\n" + code + "\n")
        path.chmod(0o700)
        return path

    def setup_probe(self):
        self.shim("uname", "echo Darwin")
        self.shim("sw_vers", 'if [ "$1" = -buildVersion ]; then echo 26C5035r; else echo 27.3; fi')
        self.shim("sysctl", '''
[ "$1" = -n ] || exit 2
case "$2" in
  kern.osversion) echo "${TEST_BUILD:-26C5035r}" ;;
  kern.osproductversion) echo 27.3 ;;
  kern.piano_cua_compat) echo 0 ;;
  machdep.piano_gpu_v2_ws) echo "${TEST_WS:-1}" ;;
  *) exit 1 ;;
esac''')
        self.shim("plutil", '''
case "$2" in
  CFBundleExecutable) [ -z "${BAD_EXE:-}" ] || { echo Other; exit; }
    case "$6" in *Client.app/*) echo SkyComputerUseClient ;; *) echo SkyComputerUseService ;; esac ;;
  CFBundleShortVersionString) echo 26.1222.1002638 ;;
  *) echo 1002638 ;;
esac''')
        signature = self.shim("codesign", r'''
# Model codesign(1) argument semantics, not just the presence of the team.
target=${!#}
printf 'PRIVATE_MARKER %s\n' "$target" >&2
case "${BAD_TOOL:-}" in
  unavailable) exit 127 ;;
  timeout) kill -ALRM "$$" ;;
esac
case "$target" in
  "$0")
    [[ $# = 3 && $1 = --verify ]] || exit 2
    case "$2" in
      '-R=anchor apple') exit 0 ;;
      '-R=never') if [ "${BAD_TOOL:-}" = ignored ]; then exit 0; fi; exit 3 ;;
      *) exit 2 ;;
    esac ;;
  *Client.app|67298) id=com.openai.sky.CUAService.cli ;;
  *'Computer Use.app'|67297) id=com.openai.sky.CUAService ;;
  *) exit 2 ;;
esac
case "$1" in
  --display)
    [[ $# = 3 && $2 = --verbose=4 ]] || exit 2
    if [ "$target" = 67297 ]; then
        echo "Executable=$LIVE_EXE" >&2
        echo "CDHash=${LIVE_HASH:-e9f7b8f609c50284a090d67b5fdc7de32b78e24d}" >&2
        exit 0
    fi
    echo "CDHash=${DISK_HASH:-e9f7b8f609c50284a090d67b5fdc7de32b78e24d}" >&2
    case "${BAD_SIG:-}" in
      unsigned) echo 'code object is not signed at all' >&2; exit 1 ;;
      hidden) exit 0 ;;
      wrong-team) echo 'TeamIdentifier=PRIVATE_MARKER' >&2 ;;
      wrong-id) id=PRIVATE_MARKER; echo 'TeamIdentifier=2DC432GLL2' >&2 ;;
      adhoc) echo 'TeamIdentifier=not set' >&2; echo 'Signature=adhoc' >&2 ;;
      *) echo 'TeamIdentifier=2DC432GLL2' >&2 ;;
    esac
    echo "Identifier=$id" >&2
    echo 'CodeDirectory v=20500 size=456 flags=0x10000(runtime) hashes=8+5' >&2
    exit 0 ;;
  --verify) ;;
  *) exit 2 ;;
esac
if [ "$#" = 3 ] && [ "$2" != --strict ]; then
    req='-R=anchor apple generic and certificate leaf[subject.OU] = "2DC432GLL2" and identifier "'$id'"'
    [[ "$2" = "$req" ]] || exit 2
    case "$target" in
      67297|67298)
        case "${BAD_LIVE:-}" in
          gone) echo 'No such process' >&2; exit 1 ;;
          mismatch) exit 3 ;;
        esac
        exit 0 ;;
    esac
    case "${BAD_SIG:-}" in
      mismatch|wrong-team|wrong-id|adhoc) exit 3 ;;
      syntax) echo 'syntax error' >&2; exit 1 ;;
    esac
elif [ "$#" = 3 ] && [ "$2" = --strict ]; then
    if [ "${BAD_SIG:-}" = strict ]; then
        echo 'a sealed resource is missing or invalid' >&2
        exit 1
    fi
elif [ "$#" != 2 ]; then
    echo 'No such file or directory' >&2
    exit 1
fi
case "${BAD_SIG:-}" in
    unsigned) echo 'code object is not signed at all' >&2; exit 1 ;;
    integrity) echo 'invalid signature (code or signature modified)' >&2; exit 1 ;;
    cert) echo 'CSSMERR_TP_NOT_TRUSTED' >&2; exit 1 ;;
    denied) echo 'Operation not permitted' >&2; exit 1 ;;
    arguments) exit 2 ;;
    other) exit 1 ;;
esac''')
        ioreg = self.shim("ioreg", '''
[[ "$*" = "-rc PianoDpu" ]]
echo PRIVATE_MARKER
echo '  "piano-dpu-refresh-hz" = 144'
[ -z "${BAD_IOREG:-}" ]''')
        ps = self.shim("ps", '''
[[ "$*" = "-xww -U $UID -o pid=,comm=" ]]
echo '   67295 /PRIVATE_MARKER/SkyComputerUseServiceExtra'
echo '   67296 /PRIVATE_MARKER/SkyComputerUseSe'
case "${BAD_LIVE:-}" in
    unavailable) exit 1 ;;
    none) exit 0 ;;
    multiple) echo '   67299 /PRIVATE_MARKER/SkyComputerUseService' ;;
esac
echo '   67297 /PRIVATE_MARKER Folder/SkyComputerUseService'
echo '   67298 SkyComputerUseClient' ''')
        logs = self.shim("log", '''
[ "$1" = show ]
echo 'Created screenshot status=0 PRIVATE_MARKER'
echo 'Created screenshot status=01'
echo 'com.apple.systempreferences Skyshot'
echo 'invalidated because the client process'
echo 'Failed to configure Codex Computer Use Statsig'
echo 'Computer Use permissions are still pending -10014'
echo 'Computer Use permissions are not granted'
echo 'PRIVATE_MARKER -10009'
echo 'PRIVATE_MARKER -100099 Broken pipe'
echo 'piano-query-status=0'
if [ "${BAD_LOG:-}" = timeout ]; then kill -ALRM "$$"; fi
[ -z "${BAD_LOG:-}" ]''')
        source = PROBE.read_text().replace("PATH=/usr/bin:", f"PATH={self.work}:/usr/bin:")
        source = source.replace("/usr/bin/codesign", str(signature)).replace("/usr/bin/log ", f"{logs} ")
        source = source.replace("/System/Library/Frameworks/ApplicationServices.framework", str(self.work))
        source = source.replace("/bin/ps ", f"{ps} ")
        source = source.replace("/usr/sbin/ioreg ", f"{ioreg} ")
        source = source.replace("/Library/GPUBundles/", f"{self.work}/")
        self.script = self.work / "check.sh"
        self.script.write_text(source)
        self.lib = self.work / "Frameworks/HIServices.framework/HIServices"
        self.lib.parent.mkdir(parents=True)
        self.app = self.work / "PRIVATE_MARKER ChatGPT.app"
        svc = self.app / "Contents/Resources/cua_node/lib/node_modules/@oai/sky/Codex Computer Use.app"
        cli = svc / "Contents/SharedSupport/SkyComputerUseClient.app"
        for bundle, role in [(svc, "Service"), (cli, "Client")]:
            binary = bundle / "Contents/MacOS" / f"SkyComputerUse{role}"
            binary.parent.mkdir(parents=True)
            binary.touch()
            if role == "Service":
                self.svc_exe = binary
                # Include a literal crossing the scanner's read boundary.
                binary.write_bytes(b"x" * 65530 + b"kAXTrustedCheckOptionTargetBundleIdentifier"
                                   b"\0kAXTrustedCheckTargetAllApplications\0")

    def probe(self, *args, **variables):
        result = subprocess.run(["bash", self.script, "--app", self.app, *args],
                                env={**os.environ, "LIVE_EXE": str(self.svc_exe), **variables}, capture_output=True,
                                check=True, text=True, timeout=20)
        for private in ("PRIVATE_MARKER", "67297", "67298", "2DC432GLL2", str(self.work)):
            self.assertNotIn(private, result.stdout + result.stderr)
        self.assertEqual(result.stderr, "")
        return result.stdout

    def library(self, *names):
        source = "".join(f"int {name};\n" for name in names)
        subprocess.run([*CC, "-x", "c", "-shared", "-fPIC", "-o", self.lib, "-"],
                       input=source, text=True, check=True)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("perl"),
                         "Linux dlopen adapter requires Perl")
    def test_probe(self):
        self.setup_probe()
        self.assertIn("ax.environment=inconclusive", self.probe())
        self.library("AXIsProcessTrusted")
        self.assertIn("ax.environment=inconclusive", self.probe())
        controls = ["AXIsProcessTrusted", "AXIsProcessTrustedWithOptions", "kAXTrustedCheckOptionPrompt"]
        self.library(*controls)
        out = self.probe("--logs")
        for marker in ("piano-cua-check 3", "codesign.controls=ok",
                       "service.display=ok identifier=match team=match adhoc=no",
                       "pending=1 not_granted=2 broken_pipe=1",
                       "ax.environment=matches-beta1-gap", "service.signature=match",
                       "client.signature=match", "kern.piano_cua_compat=0",
                       "kern.piano_cua_service_reads=unknown", "host.version=26.1222.1002638",
                       "screenshot_ok=1 settings_skyshot=1 xpc_invalidated=1 statsig_failed=1"):
            self.assertIn(marker, out)
        self.assertIn("service.ax_option_names=both", out)
        self.svc_exe.write_bytes(b"kAXTrustedCheckTargetAllApplications")
        self.assertIn("service.ax_option_names=one", self.probe())
        self.svc_exe.write_bytes(b"other")
        self.assertIn("service.ax_option_names=none", self.probe())
        self.assertNotIn("logs.5m", self.probe())
        self.assertIn("ax.environment=other", self.probe(TEST_BUILD="26C62"))
        self.assertIn("client.signature=unexpected-executable", self.probe(BAD_EXE="1"))
        for error in ("1", "timeout"):
            incomplete = self.probe("--logs", BAD_LOG=error)
            self.assertIn("logs.5m=unavailable", incomplete)
            self.assertNotIn("screenshot_ok=", incomplete)
        self.library(*controls, "kAXTrustedCheckOptionTargetBundleIdentifier")
        self.assertIn("ax.target_bundle=1 ax.all_applications=0", self.probe())
        self.library(*controls, "kAXTrustedCheckOptionTargetBundleIdentifier",
                     "kAXTrustedCheckTargetAllApplications")
        self.assertIn("ax.target_bundle=1 ax.all_applications=1", self.probe())
        self.assertIn("ax.environment=other", self.probe())

        # The mock enforces the SDK man page. Removing '=' models the old
        # file-argument bug and must invalidate a previously successful run.
        self.script.write_text(self.script.read_text().replace('-R="$req"', '-R "$req"'))
        bad = self.probe()
        self.assertIn("service.signature=unverified basic=ok strict=ok requirement=missing-file(1)", bad)
        self.assertNotIn(".signature=match", bad)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("perl"),
                         "Linux codesign adapter requires Perl")
    def test_signatures(self):
        self.setup_probe()
        for mode, marker in [
            ("strict", "basic=ok strict=resources(1) requirement=ok"),
            ("mismatch", "basic=ok strict=ok requirement=requirement-mismatch(3)"),
            ("wrong-team", "identifier=match team=other"),
            ("wrong-id", "identifier=other team=match"),
            ("adhoc", "team=missing adhoc=yes"),
            ("hidden", "identifier=unknown team=unknown adhoc=unknown"),
            ("unsigned", "display=unsigned(1)"),
            ("cert", "basic=certificate(1)"),
            ("integrity", "basic=integrity(1)"),
            ("syntax", "requirement=syntax(1)"),
            ("arguments", "requirement=arguments(2)"),
            ("denied", "basic=access(1)"),
            ("other", "basic=failed(1)"),
        ]:
            with self.subTest(mode=mode):
                out = self.probe(BAD_SIG=mode)
                self.assertIn(marker, out)
                self.assertIn("service.signature=unverified", out)
                self.assertIn("client.signature=unverified", out)
                self.assertIn("service.ax_option_names=both", out)
        for mode, marker in [("ignored", "codesign.never=ok"),
                             ("unavailable", "basic=tool-unavailable(127)"),
                             ("timeout", "basic=timeout(142)")]:
            with self.subTest(mode=mode):
                out = self.probe(BAD_TOOL=mode)
                self.assertIn(marker, out)
                self.assertIn("codesign.controls=inconclusive", out)
                self.assertNotIn(".signature=match", out)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("perl"),
                         "Linux process adapter requires Perl")
    def test_live(self):
        self.setup_probe()
        self.assertNotIn(".live=", self.probe())
        out = self.probe("--live", "--logs")
        self.assertIn("piano.refresh_hz=144 gpu_v2_ws=1 metal_v2_bundle=not-found", out)
        (self.work / "NativeAdrenoMetalV2.bundle").mkdir()
        self.assertIn("piano.refresh_hz=unknown gpu_v2_ws=unknown metal_v2_bundle=present",
                      self.probe("--live", TEST_WS="PRIVATE_MARKER", BAD_IOREG="1"))
        self.assertIn("service.live=ok source=same-file", out)
        self.assertIn("client.live=ok source=unknown", out)
        self.assertIn("service.live=ok source=other-file",
                      self.probe("--live", LIVE_EXE=str(self.script)))
        for mode, marker in [("multiple", "multiple"), ("none", "not-observed"),
                             ("unavailable", "unavailable"), ("gone", "exited(1)"),
                             ("mismatch", "requirement-mismatch(3)")]:
            with self.subTest(mode=mode):
                out = self.probe("--live", BAD_LIVE=mode)
                self.assertIn("service.live=" + marker, out)
                self.assertIn("service.signature=match", out)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("perl"),
                         "Linux signature adapter requires Perl")
    def test_pinned_service_reports(self):
        self.setup_probe()
        original = "5140f486e5260539b876725de1fcd55e87a97bd6"
        live = self.probe("--live", LIVE_HASH=original)
        self.assertIn("service.live=ok source=same-file build_id=trial", live)
        self.assertIn("service.build_id=target", live)
        self.assertNotIn("client.build_id", live)
        different = self.probe("--live", LIVE_HASH="f" * 40, DISK_HASH=original)
        self.assertIn("source=same-file build_id=other", different)
        self.assertIn("service.build_id=trial", different)
        self.assertNotIn("f" * 40, different)
        for env in ({"BAD_LIVE": "mismatch", "BAD_SIG": "integrity"},
                    {"BAD_TOOL": "ignored"}, {"DISK_HASH": "abc", "LIVE_HASH": "abc"}):
            failed = self.probe("--live", **env)
            self.assertIn("source=same-file build_id=unknown", failed)
            self.assertIn("service.build_id=unknown", failed)
            self.assertNotIn("build_id=target", failed)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("perl"),
                         "Linux file adapter requires Perl")
    def test_bounded_scan(self):
        self.setup_probe()
        with self.svc_exe.open("wb") as out:
            out.truncate(128 * 1024 * 1024 + 1)
        self.assertIn("service.ax_option_names=unknown", self.probe())
        self.svc_exe.unlink()
        self.svc_exe.symlink_to(self.script)
        self.assertIn("service.ax_option_names=unknown", self.probe())
        self.assertNotIn("service.ax_option_names", self.probe(BAD_EXE="1"))


if __name__ == "__main__":
    unittest.main()
