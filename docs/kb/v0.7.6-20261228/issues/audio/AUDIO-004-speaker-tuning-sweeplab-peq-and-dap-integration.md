# AUDIO-004: Speaker tuning — SweepLab A/B measurement yields PEQ + GEQ targets pending DAP/host integration

| Field | Value |
|---|---|
| ID | AUDIO-004 |
| Subsystem | PianoAudio / speaker playback tuning (MIPLAY DAP 0x411f, `spk-dolby.bin`) |
| Status | mitigated |
| Target | 26C5035r on SM8750 speaker hardware, measured against HyperOS stock speaker path |
| Affected Files | docs/tuning/speaker-sweeplab-peq.md, tooling/audio/spk-dolby-extract.py, drivers/PianoAudio/AudioSpkProt.h |

## Symptom

The macOS speaker path plays through the stock ACDB calibration, whose DAP
response does not match what the speaker drivers produce on the tablet.
A dual-platform sweep (Android stock, same room, same unit, 20 Hz–20 kHz,
121 log-spaced bands, both curves normalised to 500–2000 Hz) gives the
Android-minus-macOS difference: +11.7 dB peak around 130–150 Hz, −6.2 dB
around 597–632 Hz, +3..+5 dB across 1–8 kHz, and a +15 dB shelf above
12 kHz. The largest single deviation is +15.2 dB at 17825 Hz; the deepest
dip is −6.23 dB at 597 Hz.

## Root Cause

The speaker response is the sum of the acoustic load, the FS19xx amplifier
chain, and the runtime calibration the driver loads from the owner's
private `spk-dolby.bin` (MIPLAY subgraph `0xb000019f`, Dolby DAP
`0x411f`). That file carries the stock ACDB calibration plus the Dolby
values from the owner's `dax-default.xml`; it has no entry that corrects
the measured Android-vs-macOS transfer difference. The driver itself
never stores tuning (`AudioSpkProt.h` header comment) — it only transmits
parameters extracted from those private files, with the DAP pregain
tracking master volume through `SPK_PREG_MUTE` in 1/16 dB units.

## Fix / Decision

- Measurement and filter derivation are delivered as data, not as driver
  code: `docs/tuning/speaker-sweeplab-peq.md` carries the recovery method
  (declipped 2.99–5.97 kHz macOS band, −2150 ppm clock correction,
  1 kHz alignment delta −0.006 dB, 88/121 bands valid) and three filter
  sets derived from the difference curve with SweepLab and fitted in eqMac.
- Priority for whoever lands the change: (1) 10-band PEQ, preamp −8.3 dB;
  (2) 31-band graphic EQ, preamp −9.4 dB; (3) 10-band graphic EQ, preamp
  −12.0 dB. Use the first set that the integration target can express.
- Integration is deliberately left open: the tuning belongs in whichever
  component the maintainer chooses — the private `spk-dolby.bin` MAP rows
  for the DAP (via `spk-dolby-extract.py`), a host-side equaliser, or a
  later driver-side PEQ block. No commit here mutates `main` runtime code.
- Rejected: baking the curve into `AudioSpkProt.c` or flattening it into a
  single shelf. The DAP pregain is a 4-byte parameter in 1/16 dB and the
  driver's check refuses mismatched parameter sets; a single shelf cannot
  reproduce the 597 Hz −6.2 dB notch plus the 12 kHz shelf.

## Verification & Guardrails

- The sweep data and fits are reproducible from the methodology in
  `docs/tuning/speaker-sweeplab-peq.md`; the raw CSVs are not committed.
- Once integrated: `tooling/audio/spk-dolby-extract.py check FILE` must
  accept the rebuilt `spk-dolby.bin`, and the stock DAP pregain range
  (`SPK_PREG_MUTE = -2080`) must bound any new pregain entry.
- Privacy gate: PR carries only markdown + `issues.json`; no binaries,
  no `.bin`, no measurement fixtures, no device identity data.
