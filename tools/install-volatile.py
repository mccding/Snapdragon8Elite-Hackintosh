#!/usr/bin/env python3
"""Zero-write volatile RAM boot (data-persist=0) entry point.

Detects the tablet's RAM via ``adb shell cat /proc/meminfo``, picks the
matching pre-built variant, verifies its SHA-256 against
``<package-dir>/manifest.json``, and prints the exact ``fastboot boot``
command. Dry-run by default: nothing is executed and nothing is written.
``--execute`` runs the command only after explicit user confirmation.
``fastboot flash`` and any partition command are never used.

Variant table (docs/zh-CN/install.md, docs/testkit/ONE-PACKAGE.md):

    MemTotal >= 18 GiB  -> 24g  (21/22 GiB window, 3 GiB volatile)
    MemTotal >= 13 GiB  -> 16g  (13/14 GiB window, 3 GiB volatile)
    MemTotal >=  9 GiB  -> 12g  ( 8/10 GiB window, 2 GiB volatile)
    MemTotal <   9 GiB  ->  8g  ( 5/ 6 GiB window, 1.5 GiB volatile)
    universal package   -> auto (22 GiB ceiling auto-clamped at boot for 8/12/16/24 GiB)

``fastboot getvar`` is never used for RAM detection. If ``adb`` is missing,
offline, or fails, the script falls back safely to ``12g`` (or an ``auto``
universal manifest entry when present) with a warning, or accepts an explicit
``--ram 24|16|12|8|auto`` override.

Manifest format (one entry per variant)::

    {
      "variants": [
        {"ram": "24g", "file": "boot-piano-macos-ram-24g.img",
         "sha256": "<64 hex>", "window": "0x540000000", "volatile_mib": 3072},
        ...
      ]
    }
"""

import argparse
import hashlib
import json
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

# MemTotal thresholds in KiB (18 GiB / 13 GiB / 9 GiB).
KB_18GIB = 18 * 1024 * 1024
KB_13GIB = 13 * 1024 * 1024
KB_9GIB = 9 * 1024 * 1024

VARIANTS = {
    "24g": {"window": "0x540000000", "volatile_mib": 3072, "min_kb": KB_18GIB},
    "16g": {"window": "0x340000000", "volatile_mib": 3072, "min_kb": KB_13GIB},
    "12g": {"window": "0x200000000", "volatile_mib": 2048, "min_kb": KB_9GIB},
    "8g": {"window": "0x17fe00000", "volatile_mib": 1536, "min_kb": 0},
    "auto": {"window": "0x57fe00000", "volatile_mib": 3072, "min_kb": 0},
}

RAM_ALIASES = {"24": "24g", "24g": "24g", "16": "16g", "16g": "16g",
               "12": "12g", "12g": "12g", "8": "8g", "8g": "8g",
               "auto": "auto"}


def parse_meminfo_kb(text):
    """Return MemTotal in KiB from /proc/meminfo text, or None if absent."""
    for line in text.splitlines():
        if line.startswith("MemTotal:"):
            parts = line.split()
            if len(parts) >= 2:
                try:
                    return int(parts[1])
                except ValueError:
                    return None
    return None


def select_variant_for_kb(kb):
    """Pick the variant name for a MemTotal value in KiB (None -> safe 12g)."""
    if kb is None:
        return "12g"
    if kb >= KB_18GIB:
        return "24g"
    if kb >= KB_13GIB:
        return "16g"
    if kb >= KB_9GIB:
        return "12g"
    return "8g"


def detect_ram_kb(runner=None, which=None):
    """Query the device via adb. Returns (kb or None, warning string or None).

    ``runner`` is injectable for tests: a callable taking an argv list and
    returning (returncode, stdout, stderr). Defaults to subprocess.run.
    """
    if runner is None:
        def runner(argv):
            proc = subprocess.run(argv, capture_output=True, text=True, timeout=30)
            return proc.returncode, proc.stdout, proc.stderr
    if (which or shutil.which)("adb") is None:
        return None, "adb not found on PATH"
    try:
        rc, out, _err = runner(["adb", "shell", "cat", "/proc/meminfo"])
    except Exception as exc:  # timeout, spawn failure, ...
        return None, f"adb query failed ({exc})"
    if rc != 0:
        return None, f"adb shell returned exit code {rc}"
    kb = parse_meminfo_kb(out)
    if kb is None:
        return None, "MemTotal not found in /proc/meminfo"
    return kb, None


def sha256_file(path, chunk=1 << 20):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(chunk), b""):
            digest.update(block)
    return digest.hexdigest()


def load_manifest(package_dir):
    manifest_path = Path(package_dir) / "manifest.json"
    try:
        with open(manifest_path, "r", encoding="utf-8") as handle:
            return json.load(handle)
    except FileNotFoundError:
        raise SystemExit(f"manifest.json not found in {package_dir}")
    except (OSError, ValueError) as exc:
        raise SystemExit(f"cannot read {manifest_path}: {exc}")


def verify_manifest_entry(package_dir, entry):
    """Verify one manifest entry's file exists and matches its sha256.

    Returns the resolved Path. Exits non-zero (SystemExit) on a missing
    file, a missing sha256 field, or a hash mismatch.
    """
    package_dir = Path(package_dir)
    name = entry.get("file")
    expected = str(entry.get("sha256", "")).lower()
    if not name or not expected:
        raise SystemExit(f"manifest entry {entry.get('ram', '?')!r} lacks file/sha256")
    path = package_dir / name
    if not path.is_file():
        raise SystemExit(f"variant image missing: {path}")
    actual = sha256_file(path)
    if actual.lower() != expected:
        raise SystemExit(
            f"SHA-256 mismatch for {path}:\n  expected {expected}\n  actual   {actual}"
        )
    return path


def find_variant_entry(manifest, variant):
    variants = manifest.get("variants", [])
    for entry in variants:
        if entry.get("ram") == variant or entry.get("ram") == variant.rstrip("g"):
            return entry
    if variant != "auto":
        for entry in variants:
            if entry.get("ram") == "auto":
                return entry
    raise SystemExit(f"no manifest entry for variant {variant!r}")


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--ram", metavar="24|16|12|8|auto",
                    help="force a variant (or universal auto image) instead of auto-detecting via adb")
    ap.add_argument("--package-dir", metavar="DIR", default=".",
                    help="package directory containing manifest.json (default: .)")
    ap.add_argument("--execute", action="store_true",
                    help="run the fastboot boot command after confirmation "
                         "(default: print only)")
    args = ap.parse_args(argv)

    if args.ram:
        variant = RAM_ALIASES.get(args.ram.lower())
        if variant is None:
            ap.error(f"--ram must be 24, 16, 12, 8 or auto (got {args.ram!r})")
    else:
        kb, warning = detect_ram_kb()
        if warning:
            print(f"WARNING: {warning}; falling back to the safe 12g variant "
                  "(or universal auto entry when present). Use --ram 24|16|12|8|auto to override.",
                  file=sys.stderr)
            variant = "12g"
        else:
            variant = select_variant_for_kb(kb)
            print(f"Detected MemTotal {kb} KiB -> variant {variant} "
                  f"({VARIANTS[variant]['window']} window, "
                  f"{VARIANTS[variant]['volatile_mib']} MiB volatile)")

    manifest = load_manifest(args.package_dir)
    entry = find_variant_entry(manifest, variant)
    path = verify_manifest_entry(args.package_dir, entry)
    print(f"Verified {path} (sha256 {entry['sha256']})")

    boot_args = ["fastboot", "boot", str(path)]
    command = shlex.join(boot_args)
    if not args.execute:
        print(command)
        return 0
    if shutil.which("fastboot") is None:
        print("ERROR: fastboot not found on PATH", file=sys.stderr)
        return 1
    try:
        answer = input(f"Run `{command}`? [y/N] ")
    except EOFError:
        answer = ""
    if answer.strip().lower() != "y":
        print("Aborted; nothing was executed.")
        return 0
    proc = subprocess.run(boot_args)
    return proc.returncode


if __name__ == "__main__":
    sys.exit(main())
