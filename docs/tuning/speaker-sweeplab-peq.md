# Speaker Tuning Data — SweepLab Dual-Platform Sweep (Android vs macOS)

This document carries the measured speaker tuning targets for the
PianoAudio speaker path. It is data only: no driver code changes. The
integration point is left to the maintainer — the natural host is the
private `spk-dolby.bin` pipeline (`tooling/audio/spk-dolby-extract.py`,
Dolby DAP `0x411f` in the MIPLAY subgraph `0xb000019f`), but a
host-side equaliser or a later driver-side PEQ block would work equally
well. Priority: use the **PEQ** set first; fall back to the **31-band**
set if the target cannot express parametric filters; the **10-band**
set is the last resort.

## Measurement Method

- Tool: [SweepLab](https://github.com/Etercept/SweepLab), dual-platform
  logarithmic sweep, 20 Hz–20 kHz, 121 bands.
- Environment: same physical room, same tablet hardware, microphone at
  the same position for both takes. Android stock speaker path vs macOS
  (this repo's PianoAudio speaker path).
- macOS take recovery: the 2.99–5.97 kHz band was clipped and was
  reconstructed by declip interpolation; a −2150 ppm clock drift between
  the two captures was corrected before comparison.
- Both curves normalised to the 500–2000 Hz mean; alignment delta at
  1 kHz after correction: −0.006 dB.
- Validity: 88 of 121 bands measured cleanly on both takes; the rest
  fall inside the declipped band or the noise floor and are excluded
  from the fit.
- Difference curve (Android minus macOS, 1 kHz-aligned) headline
  deviations: +11.7 dB peak around 130–150 Hz, −6.2 dB notch around
  600 Hz, +3..+5 dB across 1–8 kHz, +15 dB shelf above 12 kHz.
  Largest single deviation: +15.2 dB at 17825 Hz. Deepest dip:
  −6.23 dB at 597 Hz.
- Raw CSV files and charts are not committed (privacy/oss-parity
  contract); the tables below are the deliverable.

## Priority 1 — Parametric EQ (10 filters, preamp −8.3 dB)

Fit target: eqMac Expert Equalizer. Use this set whenever the integration
target supports arbitrary filter type / frequency / Q / gain tuples.

| Filter Type | Frequency (Hz) | Q | Gain (dB) |
|---|---|---|---|
| Low shelf | 105 | 0.70 | +5.2 |
| Peaking | 28 | 1.99 | −1.2 |
| Peaking | 50 | 2.96 | −2.0 |
| Peaking | 88 | 2.76 | +1.8 |
| Peaking | 158 | 0.90 | +7.3 |
| Peaking | 608 | 1.53 | −9.3 |
| Peaking | 745 | 5.34 | +2.5 |
| Peaking | 1892 | 2.08 | +2.5 |
| Peaking | 2897 | 2.35 | −6.9 |
| High shelf | 10000 | 0.70 | +7.1 |

Preamp: −8.3 dB. The preamp prevents the +7.3 dB 158 Hz peak and the
+7.1 dB 10 kHz shelf from clipping the FS19xx amplifier input on
program material that already has energy there.

## Priority 2 — 31-Band Graphic EQ (preamp −9.4 dB)

Use when the target exposes only fixed 1/3-octave bands.

| Frequency (Hz) | Gain (dB) |
|---|---|
| 20 | +5.3 |
| 25 | +4.0 |
| 32 | +3.8 |
| 40 | +3.8 |
| 50 | +3.6 |
| 63 | +5.3 |
| 80 | +5.6 |
| 101 | +6.0 |
| 127 | +6.0 |
| 160 | +6.0 |
| 202 | +4.1 |
| 254 | +1.0 |
| 320 | +0.7 |
| 403 | −3.7 |
| 508 | −6.3 |
| 640 | −6.0 |
| 806 | −4.0 |
| 1016 | −3.0 |
| 1280 | −1.0 |
| 1613 | −0.1 |
| 2032 | −1.0 |
| 2560 | −5.5 |
| 3225 | −5.7 |
| 4064 | −0.4 |
| 5120 | +1.5 |
| 6451 | +1.3 |
| 8127 | +2.1 |
| 10240 | +2.6 |
| 12902 | +5.1 |
| 16255 | +6.0 |
| 20480 | +6.0 |

Preamp: −9.4 dB.

## Priority 3 — 10-Band Graphic EQ (preamp −12.0 dB)

Last resort, for targets that expose only ISO octave bands.

| Frequency (Hz) | Gain (dB) |
|---|---|
| 31 | +4.3 |
| 63 | +3.7 |
| 125 | +7.9 |
| 250 | +4.3 |
| 500 | −7.5 |
| 1000 | −0.7 |
| 2000 | +0.3 |
| 4000 | −3.9 |
| 8000 | +0.9 |
| 16000 | +12.0 |

Preamp: −12.0 dB. The +12 dB at 16 kHz is the least trustworthy number
in this table (it sits at the edge of the valid measurement window);
treat it as a coarse shelf, not a target to hit exactly.

## Integration Notes

- **Where the tuning belongs.** The driver itself stores no tuning:
  `drivers/PianoAudio/AudioSpkProt.h` states the calibration comes at
  run time from private files. `spk-dolby.bin` (built by
  `tooling/audio/spk-dolby-extract.py build ACDB DAX MAP OUT`) carries
  every MIPLAY parameter, including Dolby DAP `0x411f` values from the
  owner's `dax-default.xml`. A PEQ set can be mapped into DAP parameters
  through MAP rows (`ieq` / `geq` sources), or shipped as a separate
  host-side EQ chain. Either path keeps the runtime contract unchanged:
  the driver reads the file, validates it (`spk_mip_parse`), and sends
  parameters with `spk_set_params`.
- **Pregain guardrail.** The DAP pregain is a 4-byte parameter in 1/16 dB
  units, floor `SPK_PREG_MUTE = -2080` (−130 dB), tracked to master
  volume when `+4` is set on `machdep.piano_audio_miplay`. Any preamp
  value added by this tuning must stay inside the DAP's accepted range
  and must not replace the driver's volume-tracking pregain.
- **Validation.** After building a new `spk-dolby.bin`, run
  `spk-dolby-extract.py check FILE` and confirm the driver's readiness
  sysctl (`machdep.piano_audio_spk_state`) reports `miplay ready active`
  with zero fallbacks on the device.
