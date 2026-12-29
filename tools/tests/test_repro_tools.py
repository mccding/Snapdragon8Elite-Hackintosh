#!/usr/bin/env python3
"""Offline unit tests for tools/gen-identity.py, tools/install-volatile.py,
and tools/doctor.sh. Pure Python 3 stdlib; no device, no network, no builds.

Run: python3 -m unittest discover -s tools/tests -v
"""

import hashlib
import importlib.util
import os
import re
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


gen_identity = load_module("gen_identity", TOOLS / "gen-identity.py")
install_volatile = load_module("install_volatile", TOOLS / "install-volatile.py")

SERIAL_RE = re.compile(r"^[CDFGHJKLMNPQRTVWXY0123456789]{10}$")
MAC_RE = re.compile(r"^([0-9a-f]{2}:){3}[0-9a-f]{2}$")


class TestGenIdentity(unittest.TestCase):
    def test_new_identity_formats(self):
        ident = gen_identity.new_identity()
        self.assertTrue(SERIAL_RE.match(ident["PIANO_SERIAL"]),
                        ident["PIANO_SERIAL"])
        self.assertTrue(MAC_RE.match(ident["PIANO_MAC_PREFIX"]))
        first = int(ident["PIANO_MAC_PREFIX"].split(":")[0], 16)
        # Locally administered (bit 1 set) and unicast (bit 0 clear).
        self.assertEqual(first & 0x01, 0, "MAC prefix must be unicast")
        self.assertEqual(first & 0x02, 0x02, "MAC prefix must be locally administered")
        parsed = uuid.UUID(ident["PIANO_PLATFORM_UUID"])
        self.assertEqual(parsed.version, 4)
        self.assertEqual(ident["PIANO_PLATFORM_UUID"], ident["PIANO_PLATFORM_UUID"].upper())

    def test_print_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            env = Path(tmp) / "config" / "machine.env"
            rc = gen_identity.main(["--print", "--env-file", str(env)])
            self.assertEqual(rc, 0)
            self.assertFalse(env.exists())

    def test_write_creates_0600_and_refuses_second_without_force(self):
        with tempfile.TemporaryDirectory() as tmp:
            env = Path(tmp) / "config" / "machine.env"
            self.assertEqual(gen_identity.main(["--env-file", str(env)]), 0)
            self.assertTrue(env.is_file())
            self.assertEqual(stat.S_IMODE(env.stat().st_mode), 0o600)
            first = env.read_text()
            self.assertTrue(re.search(r"^PIANO_SERIAL=[CDFGHJKLMNPQRTVWXY0123456789]{10}$", first, re.MULTILINE))
            # Second run without --force must refuse and leave the file alone.
            self.assertEqual(gen_identity.main(["--env-file", str(env)]), 1)
            self.assertEqual(env.read_text(), first)
            # --force replaces the identity.
            self.assertEqual(gen_identity.main(["--env-file", str(env), "--force"]), 0)
            self.assertNotEqual(env.read_text(), first)

    def test_example_is_copied_when_present(self):
        with tempfile.TemporaryDirectory() as tmp:
            example = Path(tmp) / "config" / "machine.env.example"
            example.parent.mkdir(parents=True)
            example.write_text("# template\nPIANO_SERIAL=\n")
            env = Path(tmp) / "config" / "machine.env"
            self.assertEqual(gen_identity.main(["--env-file", str(env)]), 0)
            self.assertIn("# template", env.read_text())
            self.assertTrue(re.search(r"^PIANO_SERIAL=[CDFGHJKLMNPQRTVWXY0123456789]{10}$", env.read_text(), re.MULTILINE))


class TestInstallVolatile(unittest.TestCase):
    def test_parse_meminfo_kb(self):
        self.assertEqual(install_volatile.parse_meminfo_kb("MemTotal:       22966628 kB\n"), 22966628)
        self.assertIsNone(install_volatile.parse_meminfo_kb("MemFree: 1 kB\n"))
        self.assertIsNone(install_volatile.parse_meminfo_kb(""))

    def test_select_variant_thresholds(self):
        self.assertEqual(install_volatile.select_variant_for_kb(22966628), "24g")
        self.assertEqual(install_volatile.select_variant_for_kb(18 * 1024 * 1024), "24g")
        self.assertEqual(install_volatile.select_variant_for_kb(15000000), "16g")
        self.assertEqual(install_volatile.select_variant_for_kb(13 * 1024 * 1024), "16g")
        self.assertEqual(install_volatile.select_variant_for_kb(11000000), "12g")
        self.assertEqual(install_volatile.select_variant_for_kb(9 * 1024 * 1024), "12g")
        self.assertEqual(install_volatile.select_variant_for_kb(7500000), "8g")
        self.assertEqual(install_volatile.select_variant_for_kb(None), "12g")

    def test_detect_ram_fallback_when_adb_missing(self):
        # Force a PATH without adb.
        env = dict(os.environ)
        env["PATH"] = ""
        with tempfile.TemporaryDirectory() as tmp:
            real_which = install_volatile.shutil.which
            try:
                install_volatile.shutil.which = lambda name: None
                kb, warning = install_volatile.detect_ram_kb()
            finally:
                install_volatile.shutil.which = real_which
        self.assertIsNone(kb)
        self.assertTrue(warning)
        self.assertEqual(install_volatile.select_variant_for_kb(kb), "12g")

    def test_detect_ram_via_injected_runner(self):
        def runner(argv):
            self.assertEqual(argv, ["adb", "shell", "cat", "/proc/meminfo"])
            return 0, "MemTotal:       22966628 kB\nMemFree: 1 kB\n", ""
        kb, warning = install_volatile.detect_ram_kb(runner=runner, which=lambda name: "/usr/bin/adb")
        self.assertEqual(kb, 22966628)
        self.assertIsNone(warning)
        self.assertEqual(install_volatile.select_variant_for_kb(kb), "24g")

    def _mock_package(self, tmp):
        pkg = Path(tmp)
        data = b"\x00" * 16
        (pkg / "boot-piano-macos-ram-24g.img").write_bytes(data)
        manifest = {"variants": [{
            "ram": "24g",
            "file": "boot-piano-macos-ram-24g.img",
            "sha256": hashlib.sha256(data).hexdigest(),
            "window": "0x540000000",
            "volatile_mib": 3072,
        }]}
        (pkg / "manifest.json").write_text(__import__("json").dumps(manifest))
        return pkg

    def test_verify_manifest_entry_passes_and_rejects_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = self._mock_package(tmp)
            entry = install_volatile.load_manifest(pkg)["variants"][0]
            self.assertEqual(install_volatile.verify_manifest_entry(pkg, entry).name,
                             "boot-piano-macos-ram-24g.img")
            bad = dict(entry, sha256="0" * 64)
            with self.assertRaises(SystemExit):
                install_volatile.verify_manifest_entry(pkg, bad)
            missing = dict(entry, file="nope.img")
            with self.assertRaises(SystemExit):
                install_volatile.verify_manifest_entry(pkg, missing)

    def test_printed_command_preserves_spaces_in_image_path(self):
        with tempfile.TemporaryDirectory(prefix="Pad 8 ") as tmp:
            pkg = self._mock_package(tmp)
            proc = subprocess.run(
                [sys.executable, str(TOOLS / "install-volatile.py"),
                 "--ram", "24", "--package-dir", str(pkg)],
                capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(shlex.split(proc.stdout.splitlines()[-1]),
                             ["fastboot", "boot", str(pkg / "boot-piano-macos-ram-24g.img")])
            self.assertNotIn("fastboot flash", proc.stdout)

    def test_universal_auto_and_8g_variants(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp)
            auto_data = b"\x01" * 16
            img_8g = b"\x02" * 16
            (pkg / "boot-piano-macos-ram-auto.img").write_bytes(auto_data)
            (pkg / "boot-piano-macos-ram-8g.img").write_bytes(img_8g)
            manifest = {"variants": [
                {"ram": "auto", "file": "boot-piano-macos-ram-auto.img",
                 "sha256": hashlib.sha256(auto_data).hexdigest(),
                 "window": "0x57fe00000", "volatile_mib": 3072},
                {"ram": "8g", "file": "boot-piano-macos-ram-8g.img",
                 "sha256": hashlib.sha256(img_8g).hexdigest(),
                 "window": "0x17fe00000", "volatile_mib": 1536},
            ]}
            (pkg / "manifest.json").write_text(__import__("json").dumps(manifest))
            # Explicit --ram 8 picks the exact 8g entry; --ram 16 falls back to universal auto; --ram auto picks auto.
            for ram_arg, want_file in (("8", "boot-piano-macos-ram-8g.img"),
                                       ("16", "boot-piano-macos-ram-auto.img"),
                                       ("auto", "boot-piano-macos-ram-auto.img")):
                proc = subprocess.run(
                    [sys.executable, str(TOOLS / "install-volatile.py"),
                     "--ram", ram_arg, "--package-dir", str(pkg)],
                    capture_output=True, text=True)
                self.assertEqual(proc.returncode, 0, f"ram={ram_arg}: {proc.stderr}")
                self.assertEqual(shlex.split(proc.stdout.splitlines()[-1]),
                                 ["fastboot", "boot", str(pkg / want_file)])


class TestLiveRegressionProbe(unittest.TestCase):
    @staticmethod
    def _banks_hex(sizes):
        import struct
        out = []
        base = 0x80000000
        for idx, sz in enumerate(sizes):
            b = base if idx == 0 else 0x880000000
            out.append(struct.pack("<QQ", b, sz).hex())
        while len(out) < 4:
            out.append("00" * 16)
        return "".join(out)

    def _run_ram_check(self, memsize, bootargs, banks_hex="", extra_env=None):
        with tempfile.TemporaryDirectory() as tmp:
            stub = Path(tmp)
            # Stub sysctl and ioreg; probe check 01 only needs those two.
            (stub / "sysctl").write_text(
                "#!/bin/sh\n"
                'if [ "$1" = "-n" ] && [ "$2" = "kern.bootargs" ]; then printf "%s\n" "$STUB_BOOTARGS"; exit 0; fi\n'
                'if [ "$1" = "-n" ] && [ "$2" = "hw.memsize" ]; then printf "%s\n" "$STUB_MEMSIZE"; exit 0; fi\n'
                "exit 0\n"
            )
            (stub / "sysctl").chmod(0o755)
            (stub / "ioreg").write_text(
                "#!/bin/sh\n"
                'if [ -n "$STUB_BANKS" ]; then printf "  \\"darwinboot-dram-banks\\" = <%s>\\n" "$STUB_BANKS"; fi\n'
                "exit 0\n"
            )
            (stub / "ioreg").chmod(0o755)
            # Extract lines 1..60 up to check 02 so the test runs instantaneously without diskutil/system_profiler.
            src = (TOOLS / "live-regression-probe.sh").read_text()
            head = src.split("# ---- 2. USB Host A2", 1)[0]
            harness = head + '\necho "${results[0]}"\n'
            env = {
                "PATH": f"{stub}:/usr/bin:/bin",
                "STUB_BOOTARGS": bootargs,
                "STUB_MEMSIZE": str(memsize),
                "STUB_BANKS": banks_hex,
            }
            if extra_env:
                env.update(extra_env)
            proc = subprocess.run(["bash", "-c", harness], env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return proc.stdout.strip()

    def test_multi_sku_ram_floors_and_regression_detection(self):
        # Real 16 GiB hardware banks (2 GiB + 14 GiB) at 15.05 GiB adopted -> PASS
        banks_16 = self._banks_hex([0x80000000, 0x380000000])
        out = self._run_ram_check(16162627584, "piano-mem-mode=adopted", banks_16)
        self.assertTrue(out.startswith("PASS|01 RAM|"), out)
        self.assertIn("tier=16G", out)
        # 16 GiB standard at 13.00 GiB -> PASS; regressed to 8 GiB -> FAIL
        out_std = self._run_ram_check(13956546560, "piano-mem-mode=adopted piano-mem-mode=standard", banks_16)
        self.assertTrue(out_std.startswith("PASS|01 RAM|"), out_std)
        self.assertIn("mem-mode=standard", out_std)
        out_reg16 = self._run_ram_check(8589934592, "piano-mem-mode=adopted", banks_16)
        self.assertTrue(out_reg16.startswith("FAIL|01 RAM|"), out_reg16)
        # 24 GiB banks (2 GiB + 22 GiB): 23 GiB adopted PASS, 15 GiB regression FAIL
        banks_24 = self._banks_hex([0x80000000, 0x580000000])
        self.assertTrue(self._run_ram_check(24800000000, "piano-mem-mode=adopted", banks_24).startswith("PASS|01 RAM|"))
        self.assertTrue(self._run_ram_check(16162627584, "piano-mem-mode=adopted", banks_24).startswith("FAIL|01 RAM|"))
        # 12 GiB banks (2 GiB + 10 GiB) & 8 GiB banks (2 GiB + 6 GiB)
        banks_12 = self._banks_hex([0x80000000, 0x280000000])
        self.assertTrue(self._run_ram_check(11500000000, "piano-mem-mode=adopted", banks_12).startswith("PASS|01 RAM|"))
        self.assertTrue(self._run_ram_check(8589934592, "piano-mem-mode=standard", banks_12).startswith("PASS|01 RAM|"))
        banks_8 = self._banks_hex([0x80000000, 0x180000000])
        self.assertTrue(self._run_ram_check(6800000000, "piano-mem-mode=adopted", banks_8).startswith("PASS|01 RAM|"))
        self.assertTrue(self._run_ram_check(5368709120, "piano-mem-mode=standard", banks_8).startswith("PASS|01 RAM|"))
        # Missing banks fails closed to 24 GiB floor unless PIANO_RAM_GB overrides.
        self.assertTrue(self._run_ram_check(16162627584, "piano-mem-mode=adopted", "").startswith("FAIL|01 RAM|"))
        self.assertTrue(self._run_ram_check(16162627584, "piano-mem-mode=adopted", "", {"PIANO_RAM_GB": "16"}).startswith("PASS|01 RAM|"))


class TestDoctor(unittest.TestCase):
    def test_doctor_runs_and_does_not_modify_workspace(self):
        before = {str(p.relative_to(REPO)): p.stat().st_mtime_ns
                  for p in REPO.rglob("*") if p.is_file() and ".git" not in p.parts}
        proc = subprocess.run([str(TOOLS / "doctor.sh")], cwd=str(REPO),
                              capture_output=True, text=True, timeout=120)
        self.assertIn("== summary:", proc.stdout)
        self.assertIn("PASS", proc.stdout)
        after = {str(p.relative_to(REPO)): p.stat().st_mtime_ns
                 for p in REPO.rglob("*") if p.is_file() and ".git" not in p.parts}
        self.assertEqual(before, after, "doctor.sh must not modify the workspace")
        # Exit code may be 1 if this host lacks adb/fastboot; only the
        # read-only/summary behaviour is asserted here.


if __name__ == "__main__":
    unittest.main()
