// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room VESA DisplayPort 1.4 downstream branch / HDMI protocol converter decoder
// and short-pulse IRQ_HPD decision model. Pure freestanding C++20: zero MMIO, zero stores.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "DpLinkTrain.h"

namespace pianodp {
namespace branch {

// VESA DP 1.4 DPCD offsets (public specification).
constexpr uint32_t kDpcdDfpPresent = 0x00005u;
constexpr uint32_t kDpcdDfpCount = 0x00007u;
constexpr uint32_t kDpcdDfpCapBase = 0x00080u;
constexpr uint32_t kDpcdSinkCount = 0x00200u;
constexpr uint32_t kDpcdDeviceServiceIrq = 0x00201u;
constexpr uint32_t kDpcdLane01Status = 0x00202u;
constexpr uint32_t kDpcdLane23Status = 0x00203u;
constexpr uint32_t kDpcdLaneAlignUpdated = 0x00204u;
constexpr uint32_t kDpcdSinkStatus = 0x00205u;

constexpr uint8_t kDfpTypeMask = 0x07u;
constexpr uint8_t kDfpTypeDp = 0u;
constexpr uint8_t kDfpTypeVga = 1u;
constexpr uint8_t kDfpTypeDvi = 2u;
constexpr uint8_t kDfpTypeHdmi = 3u;
constexpr uint8_t kDfpTypeOther = 4u;
constexpr uint8_t kDfpTypeDpPlusPlus = 5u;

constexpr uint8_t kIrqAutomatedTest = 1u << 1;
constexpr uint8_t kIrqCp = 1u << 2;
constexpr uint8_t kIrqMccs = 1u << 3;
constexpr uint8_t kIrqDownRepReady = 1u << 4;
constexpr uint8_t kIrqUpReqReady = 1u << 5;
constexpr uint8_t kIrqSinkSpecific = 1u << 6;

struct BranchInfo {
  bool present = false;
  bool detailedCaps = false;
  uint8_t portType = 0;        // DPCD 0x00080[2:0] or 0x00005[2:1]
  uint8_t portCount = 0;
  uint32_t maxTmdsClockKhz = 0; // from 4-byte DFP cap when detailedCaps is true (byte 1 * 2500 kHz)
  uint8_t maxBpc = 8;
  bool isHdmiConverter = false;
};

inline BranchInfo decodeBranch(const DpReceiverCaps &caps, const uint8_t *dfpCaps, size_t dfpLen)
{
  BranchInfo b{};
  b.present = caps.downstream != DpDownstreamPort::None;
  b.detailedCaps = caps.detailedPortCaps;
  b.portCount = caps.downstreamPorts;
  if (!b.present) return b;
  if (dfpCaps && dfpLen >= 1u) {
    b.portType = dfpCaps[0] & kDfpTypeMask;
    b.isHdmiConverter = (b.portType == kDfpTypeHdmi || b.portType == kDfpTypeDvi || b.portType == kDfpTypeDpPlusPlus);
    if (b.detailedCaps && dfpLen >= 4u && b.isHdmiConverter) {
      b.maxTmdsClockKhz = uint32_t(dfpCaps[1]) * 2500u;
      switch (dfpCaps[2] & 0x03u) {
        case 0: b.maxBpc = 8; break;
        case 1: b.maxBpc = 10; break;
        case 2: b.maxBpc = 12; break;
        case 3: b.maxBpc = 16; break;
      }
    }
  } else {
    b.isHdmiConverter = (caps.downstream == DpDownstreamPort::Tmds);
  }
  return b;
}

enum class IrqHpdAction : uint8_t {
  None = 0,
  RetrainLink,      // lane CR/EQ/symbol-lock or interlane align lost
  ReprobeDownstream, // sink count changed on a branch device (e.g. HDMI plug/unplug behind dongle)
  Disconnect,       // branch sink count dropped to 0
  ServiceSinkIrq,   // CP/sink-specific notification with healthy link
};

struct IrqHpdStatus {
  uint8_t sinkCount = 0;
  uint8_t deviceServiceIrq = 0;
  bool linkHealthy = false;
  IrqHpdAction action = IrqHpdAction::None;
};

// Decode DPCD 0x00200..0x00205 (6 bytes) on short-pulse IRQ_HPD.
inline IrqHpdStatus decideIrqHpd(const uint8_t status200_205[6], unsigned activeLanes,
                                 bool isBranch, uint8_t prevSinkCount)
{
  IrqHpdStatus out{};
  if (!status200_205 || !validDpLaneCount(activeLanes)) return out;
  out.sinkCount = uint8_t((status200_205[0] & 0x3fu) | ((status200_205[0] & 0x80u) >> 1));
  out.deviceServiceIrq = status200_205[1];

  bool lanesOk = true;
  for (unsigned lane = 0; lane < activeLanes; ++lane) {
    const uint8_t nib = uint8_t((status200_205[2 + lane / 2] >> (4 * (lane % 2))) & 0x0fu);
    if ((nib & 0x07u) != 0x07u) { // CR_DONE | CHANNEL_EQ_DONE | SYMBOL_LOCKED
      lanesOk = false;
      break;
    }
  }
  const bool alignOk = (status200_205[4] & 0x01u) != 0;
  out.linkHealthy = lanesOk && alignOk;

  if (isBranch) {
    if (out.sinkCount == 0u) {
      out.action = IrqHpdAction::Disconnect;
      return out;
    }
    if (out.sinkCount != prevSinkCount) {
      out.action = IrqHpdAction::ReprobeDownstream;
      return out;
    }
  }
  if (!out.linkHealthy) {
    out.action = IrqHpdAction::RetrainLink;
  } else if (out.deviceServiceIrq != 0u) {
    out.action = IrqHpdAction::ServiceSinkIrq;
  } else {
    out.action = IrqHpdAction::None;
  }
  return out;
}

}  // namespace branch
}  // namespace pianodp
