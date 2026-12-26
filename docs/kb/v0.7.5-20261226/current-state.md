# v0.7.5 State Snapshot — 2026-12-26

Release snapshot for **v0.7.5** (following v0.7.4, snapshot
`v0.7.4-20261225`). Consolidates universal memory discovery, Spectra
TFE 980 1080p30 camera + rear autofocus, keyboard/trackpad refinement,
UEFI Silk 60 FPS 4-OS boot menu, physical buttons enabled by default,
ESP deployment hardening, `PianoStatus.app` removal, and trilingual
documentation parity. The live overview is `docs/kb/current-state.md`.

## Highlights in v0.7.5

- **Universal memory discovery (8 / 12 / 16 / 24 GB)** — Adopted RAM
  discovery across all capacity SKUs (PR #19; 24 GB measured **22.99 GiB**
  usable), with `k27/0077` / `darwinboot/0006` support and adaptive GPU
  memory sizing.
- **Keyboard & trackpad polish** — Merged PR #15 (`PianoKeyboard`)
  refinements preserving immediate per-frame cursor delivery and smooth
  trackpad behavior in both the login window and boot menu.
- **Spectra TFE 980 dual camera (1080p30 + AF)** — Ported hardware ISP
  1080p30 NV12 pipeline with GT9764 rear autofocus and front portrait
  metering for Photo Booth live preview and recording (GPL-2.0-or-later
  subdirectory isolation under `drivers/PianoCamera/` and
  `tooling/camera/extension/`).
- **UEFI Silk 60 FPS parallax 4-OS boot menu** — Added
  `macOS / HyperOS / Linux / Fastboot` menu with 248 px logos, quiet
  boot defaults, `darwinboot/0007` splash/no-progress patch, and pogo
  keyboard navigation.
- **Out-of-box physical buttons (`piano-input=1`)** — Enabled tablet
  power (short-press lock / long-press shutdown) and volume keys by
  default in `configs/profiles/piano-120hz-v2.toml` and preserved
  `piano-input=1` on the split-ADT `unixnu.toml` console line
  (`< 1008 B`).
- **ESP deployment & upgrade hardening (`deploy-esp-multiboot.py`)** —
  Compacts split-ADT boot args under DarwinBoot's 1,024 B limit via
  `boot_args.fit()`, enforces biconditional `kernel.macho.gpuaddon` ↔
  ADT `/chosen/memory-map/GpuAddon` consistency (with stale cleanup and
  per-ADT `macos-prev` args), writes real `args = "root=PARTLABEL=..."`
  for Linux entries, auto-copies `/lib/firmware/nanosic/piano/MCU_Upgrade.bin`
  (`--pogo-fw`), and emits `logo = true` when `--logo-bmp` or
  `logo.bmp` is present.
- **Removed `PianoStatus.app`** — Dropped the retired menu-bar utility
  from source, staging, build/sync scripts, docs, and tests.
- **Optional Face ID guide** — Documented standalone GPL-3.0
  `RecognizeMe-piano` (`-scheme RecognizeMe` /
  `-scheme RecognizeMeSettings`) with built-in lock-screen Dynamic
  Island in the trilingual READMEs and `docs/zh-CN/troubleshooting.md`.
- **Trilingual docs & troubleshooting sync** — Updated `README.md`,
  `README.en.md`, `README.zh-TW.md` hardware-support tables (27 aligned
  rows: 22 ✅ / 3 🔧 / 2 ⏳), added the 6-item full-parity prerequisites,
  and synced them into `docs/zh-CN/troubleshooting.md` §9.

## Carried forward (3 issues)

- **AUDIO-003** (`in_progress`) — Siri microphone: IOAudio2 DataSource
  controls missing on the published capture device; forensics complete,
  fix pending real-device verification.
- **GPU-005** (`in_progress`) — Electron/ANGLE partial rendering in QQ on
  Metal V2; isolation continues.
- **DISPLAY-004** (`in_progress`) — PR #7 DMA4 hardware cursor reverted
  at `97d05d6`; real-device stutter isolation still pending,
  `piano-dpu-hwcursor=0` invariant held.
