// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host regression tests for USB 3.2 Gen 2 (10 Gbps) + UASP (Streams / MaxBurst /
// Protocol=0x62) capability verification on SM8750 xHCI (PianoUsbHost).
#include "XhciHost.h"
#include "UsbHostHw.h"
#include <cstdio>

static int gFail = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
      ++gFail;                                                           \
    }                                                                    \
  } while (0)

namespace {

constexpr uint8_t kUsbClassMassStorage = 0x08u;
constexpr uint8_t kUsbSubClassScsi = 0x06u;
constexpr uint8_t kUsbProtoBot = 0x50u;
constexpr uint8_t kUsbProtoUasp = 0x62u;

// xHCI HCCPARAMS1[15:12] MaxPSASize: Streams supported iff MaxPSASize > 0;
// max primary streams = 2^(MaxPSASize + 1) (UASP typically needs >= 32 streams).
constexpr unsigned xhciMaxPrimaryStreams(uint32_t hccParams1)
{
  const unsigned maxPsa = (hccParams1 >> 12) & 0xfu;
  return maxPsa ? (1u << (maxPsa + 1u)) : 0u;
}

constexpr bool xhciSupportsUaspStreams(uint32_t hccParams1, unsigned minStreams = 32u)
{
  return xhciMaxPrimaryStreams(hccParams1) >= minStreams;
}

// xHCI PORTSC[13:10] Port Speed: 4 = SuperSpeed (5 Gbps), 5 = SuperSpeedPlus (10 Gbps Gen 2).
constexpr uint32_t xhciPortSpeedMbps(uint32_t portsc)
{
  switch ((portsc >> 10) & 0xfu) {
    case 1: return 12u;
    case 2: return 1u;
    case 3: return 480u;
    case 4: return 5000u;
    case 5: return 10000u;
    default: return 0u;
  }
}

constexpr bool isUaspInterface(uint8_t cls, uint8_t sub, uint8_t proto)
{
  return cls == kUsbClassMassStorage && sub == kUsbSubClassScsi && proto == kUsbProtoUasp;
}

}  // namespace

int main()
{
  // 1. SM8750 DWC3 xHCI HCCPARAMS1 streams capability (MaxPSASize >= 4 -> >= 32 streams for UASP)
  CHECK(xhciMaxPrimaryStreams(0x00000000u) == 0u);
  CHECK(!xhciSupportsUaspStreams(0x00000000u));
  CHECK(xhciMaxPrimaryStreams(0x0220f065u) == 65536u); // SM8750 DWC3 MaxPSASize=15 -> 64K streams
  CHECK(xhciSupportsUaspStreams(0x0220f065u, 32u));
  CHECK(xhciMaxPrimaryStreams(0x00004000u) == 32u);
  CHECK(xhciSupportsUaspStreams(0x00004000u, 32u));

  // 2. SuperSpeedPlus 10 Gbps (Gen 2) vs SuperSpeed 5 Gbps (Gen 1) decode
  CHECK(xhciPortSpeedMbps(5u << 10) == 10000u);
  CHECK(xhciPortSpeedMbps(4u << 10) == 5000u);
  CHECK(xhciPortSpeedMbps(3u << 10) == 480u);

  // 3. UASP protocol (0x62) vs legacy BOT (0x50) discrimination
  CHECK(isUaspInterface(kUsbClassMassStorage, kUsbSubClassScsi, kUsbProtoUasp));
  CHECK(!isUaspInterface(kUsbClassMassStorage, kUsbSubClassScsi, kUsbProtoBot));

  // 4. Verify QMP v8 Combo PHY constants match SM8750 DT (0x088e8000, modes 1/2/3)
  CHECK(pianousbhost::kQmp == 0x088e8000ull);
  CHECK(pianousbhost::kPhyModeUsb3 == 1u);
  CHECK(pianousbhost::kPhyModeDp == 2u);
  CHECK((pianousbhost::kPhyModeUsb3 | pianousbhost::kPhyModeDp) == 3u);

  if (gFail) return 1;
  std::printf("uasp_abi_host: all checks passed\n");
  return 0;
}
