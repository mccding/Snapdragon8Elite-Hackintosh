// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room VESA DP 1.4 Audio SDP header ECC (GF(2^4) parity), CTA-861 Audio InfoFrame
// builder, and Audio Clock Regeneration (Maud/Naud) math for SM8750 PianoDp.
// Pure freestanding C++20: zero MMIO, zero stores, zero allocation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "DpEdid.h"

namespace pianodp {
namespace audio {

constexpr uint8_t kSdpTypeAudioTimestamp = 0x01u;
constexpr uint8_t kSdpTypeAudioStream = 0x02u;
constexpr uint8_t kSdpTypeAudioInfoFrame = 0x84u;
constexpr uint32_t kNaudFixed = 32768u; // standard DP 1.4 Naud = 0x8000

struct AudioFormat {
  uint32_t sampleRateHz = 48000u; // 32000, 44100, 48000, 88200, 96000, 176400, 192000
  uint8_t channels = 2u;          // 2..8
  uint8_t bitDepth = 16u;         // 16, 20, 24
};

constexpr bool validAudioFormat(const AudioFormat &f)
{
  const bool rateOk = f.sampleRateHz == 32000u || f.sampleRateHz == 44100u || f.sampleRateHz == 48000u ||
                      f.sampleRateHz == 88200u || f.sampleRateHz == 96000u || f.sampleRateHz == 176400u ||
                      f.sampleRateHz == 192000u;
  const bool chOk = f.channels >= 2u && f.channels <= 8u;
  const bool bitsOk = f.bitDepth == 16u || f.bitDepth == 20u || f.bitDepth == 24u;
  return rateOk && chOk && bitsOk;
}

// Compute DP 1.4 Maud for fixed Naud = 32768: Maud = round(512 * fs * Naud / (ls_clk_hz)).
// ls_clk_hz = linkRateKhz * 1000 (162/270/540/810 MHz).
struct AcrParams {
  uint32_t maud = 0;
  uint32_t naud = kNaudFixed;
  bool valid = false;
};

constexpr AcrParams computeAcr(uint32_t linkRateKhz, uint32_t sampleRateHz)
{
  AcrParams out{};
  if (!(linkRateKhz == kDpRbrKhz || linkRateKhz == kDpHbrKhz ||
        linkRateKhz == kDpHbr2Khz || linkRateKhz == kDpHbr3Khz))
    return out;
  const AudioFormat check{sampleRateHz, 2u, 16u};
  if (!validAudioFormat(check)) return out;
  const uint64_t lsClkHz = uint64_t(linkRateKhz) * 1000ull;
  const uint64_t num = 512ull * uint64_t(sampleRateHz) * uint64_t(kNaudFixed);
  out.maud = uint32_t((num + lsClkHz / 2u) / lsClkHz);
  out.naud = kNaudFixed;
  out.valid = out.maud > 0u && out.maud < (1u << 24);
  return out;
}

// VESA DP 1.4 Table 2-119: 8-bit BCH parity byte for one SDP header byte (polynomial x^8 + x^2 + x + 1).
constexpr uint8_t sdpParityByte(uint8_t hb)
{
  uint8_t p = 0;
  for (unsigned i = 0; i < 8u; ++i) {
    const uint8_t bit = uint8_t(((hb >> i) ^ (p >> 7)) & 1u);
    p = uint8_t(p << 1);
    if (bit) p ^= 0x07u; // x^2 + x + 1
  }
  return p;
}

struct SdpHeader {
  uint8_t hb[4]{};
  uint8_t pb[4]{};
};

constexpr SdpHeader encodeSdpHeader(uint8_t hb0, uint8_t hb1, uint8_t hb2, uint8_t hb3)
{
  return {{hb0, hb1, hb2, hb3},
          {sdpParityByte(hb0), sdpParityByte(hb1), sdpParityByte(hb2), sdpParityByte(hb3)}};
}

struct AudioInfoFrame {
  SdpHeader header{};
  uint8_t db[10]{}; // CTA-861-G Audio InfoFrame DB1..DB10
  bool valid = false;
};

// Build CTA-861-G Audio InfoFrame SDP (HB1=0x84, HB2=0x1b, HB3=0x48 for DP 1.4).
constexpr AudioInfoFrame buildAudioInfoFrame(const AudioFormat &fmt)
{
  AudioInfoFrame f{};
  if (!validAudioFormat(fmt)) return f;
  f.header = encodeSdpHeader(0x00u, kSdpTypeAudioInfoFrame, 0x1bu, 0x48u);
  // DB1: CT=0 (refer to stream header) | CC = channels - 1
  f.db[0] = uint8_t((fmt.channels - 1u) & 0x07u);
  // DB2/DB3: SF/SS = 0 (refer to stream header)
  f.db[1] = 0x00u;
  f.db[2] = 0x00u;
  // DB4: speaker allocation (0x00 = FL/FR for 2ch, 0x0b = 5.1, 0x13 = 7.1)
  f.db[3] = fmt.channels <= 2u ? 0x00u : fmt.channels <= 6u ? 0x0bu : 0x13u;
  f.valid = true;
  return f;
}

}  // namespace audio
}  // namespace pianodp
