// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of DpuCold.h's panel depth: which on-command table each panel ID gets, as the packets both DSI links receive.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. dpu_cold_panel_host.cpp -o dpu_cold_panel_host
#include "DpuSlices.h"
#include "DpuCold.h"
#include <cstdio>
#include <map>
#include <vector>

using namespace pianodpu;
using Bytes = std::vector<uint8_t>;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {
struct Io {
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint32_t> fifo[2];
  std::vector<Bytes> sent[2];
  uint64_t us = 0;

  explicit Io(uint32_t panelId)
  {
    regs[cold::pinIo(kPanelIdGpio)] = panelId;
    for (unsigned g : cold::kPins) regs[cold::pinCfg(g)] = cold::kPinOe;
    for (uint64_t d : kDsi) {
      regs[d + kDsiCtrl] = panel::kCtrlEnable | panel::kCtrlVideo;
      regs[d + slices::kDsiTrigCtrl] = panel::kTrigDmaSw;
    }
  }
  uint32_t rd(uint64_t pa) { return regs[pa]; }
  bool wr(uint64_t pa, uint32_t v)
  {
    if (!cold::storeAllowed(pa)) return false;
    for (unsigned l = 0; l < 2; ++l) {
      if (pa == kDsi[l] + slices::kDsiTpgFifo) fifo[l].push_back(v);
      if (pa == kDsi[l] + slices::kDsiTrigDma) {
        const uint32_t h = fifo[l].at(0);
        Bytes b;
        if (h & 0x40000000u)
          for (unsigned i = 0; i < (h & 0xffffu); ++i) b.push_back(uint8_t(fifo[l].at(1 + i / 4) >> (i % 4 * 8)));
        else b.push_back(uint8_t(h));
        sent[l].push_back(b);
        fifo[l].clear();
        regs[kDsi[l] + kDsiIntrCtrl] |= panel::kIntDmaDone;
        return true;
      }
    }
    regs[pa] = v;
    return true;
  }
  bool vddio(bool) { return true; }
  void delayUs(uint32_t n) { us += n; }
  void sleepMs(uint32_t n) { us += 1000 * n; }
  uint64_t nowUs() { return us; }
  uintptr_t irqOff() { return 0; }
  void irqRestore(uintptr_t) {}
};

size_t count(const std::vector<Bytes> &s, const Bytes &b)
{
  size_t n = 0;
  for (const Bytes &x : s) n += x == b;
  return n;
}

std::vector<Bytes> wake(uint32_t panelId, unsigned hz)
{
  Io io(panelId);
  cold::Snapshot s;
  const char *why = "";
  CHECK(cold::capture(io, cold::kPanel, s, &why));
  s.rateHz = hz;
  CHECK(cold::powerOff(io, s).ok);
  CHECK((io.sent[0] == std::vector<Bytes>{{panel::kDcsDisplayOff}, {panel::kDcsSleepIn}}));
  for (auto &l : io.sent) l.clear();
  const cold::Report on = cold::powerOn(io, s, cold::kPanel);
  if (!on.ok) std::printf("power-on: %s at %s\n", on.failed, on.step);
  CHECK(on.ok && !on.refused);
  CHECK(io.sent[0] == io.sent[1]);
  return io.sent[0];
}
}  // namespace

int main()
{
  struct Rate {
    unsigned hz;
    uint8_t b2, b3;
  };
  for (const Rate r : {Rate{144, 0x00, 0x00}, Rate{120, 0x91, 0x40}, Rate{90, 0x00, 0x80}, Rate{60, 0x91, 0x40}}) {
    const auto boe = wake(1, r.hz), csot = wake(0, r.hz);

    CHECK(boe.size() == 95 + 3 && csot.size() == 102 + 3);
    CHECK(count(boe, {0xd1, 0x00}) == 1 && count(boe, {0xbc, 0x77, 0x07}) == 1);
    CHECK(count(boe, {0xc4, 0x82}) == 0 && count(boe, {0xc4, 0x06}) == 0);
    CHECK(count(csot, {0xd1, 0x20}) == 1 && count(csot, {0xc4, 0x82}) == 1 && count(csot, {0xc4, 0x06}) == 1);
    CHECK(count(csot, {0x3b, 0x06}) == 1 && count(csot, {0x4b, 0x06}) == 1);
    CHECK(count(csot, {0xd1, 0x00}) == 0 && count(csot, {0xbc, 0x77, 0x07}) == 0);

    for (const auto *s : {&boe, &csot}) {
      if (s->size() < 5) continue;
      const size_t n = s->size();
      CHECK(count(*s, {0xb2, r.b2}) == 1 && count(*s, {0xb3, r.b3}) == 1);
      CHECK((*s)[n - 3] == Bytes{panel::kDcsSleepOut} && (*s)[n - 2] == Bytes{panel::kDcsDisplayOn});
      CHECK((*s)[n - 1] == Bytes(paneltables::kPps, paneltables::kPps + sizeof paneltables::kPps));
    }
  }

  Io dead(0xffffffffu);
  cold::Snapshot s;
  const char *why = "";
  CHECK(!cold::capture(dead, cold::kPanel, s, &why) && !s.valid);

  std::printf("dpu_cold_panel_host: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
